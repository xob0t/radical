// Unit tests for the GXP shader cache format (RGXC wrap/unwrap, identity handling, validate_gxp)
// and AOT compile-job bundle encoding/decoding (RCGJ).
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gfx/gxm/shader_cache.h"
#include "render/program_source.h"
#include "test_runner.h"

namespace {

using namespace radical::gfx;
using namespace radical::gfx::gxm;

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

// Builds a minimal syntactically valid 156-byte GXP blob that passes validate_gxp().
std::vector<uint8_t> minimal_valid_gxp() {
    std::vector<uint8_t> gxp(156, 0);
    std::memcpy(gxp.data(), "GXP\0", 4);
    const uint32_t size = uint32_t(gxp.size());
    std::memcpy(gxp.data() + 8, &size, 4);
    return gxp;
}

void test_launch_groups() {
    auto make = [](const std::string& source, std::vector<std::string> defs, Stage stage = Stage::Vertex) {
        return CgCompileJob{cache_key(stage, source, defs), stage, "test", source, defs};
    };
    const std::string src = "#if A && B\nfloat4 main() { return LONG_FLAG; }\n#endif";
    const std::vector<CgCompileJob> jobs{
        make(src, {"A", "B", "FLAG"}), make(src, {"A", "UNUSED", "B"}), make(src, {"B", "A"}),
        make(src, {"A"}), make(src, {"A", "B"}, Stage::Fragment), make(src + " ", {"A", "B"})};
    auto groups = group_launch_jobs(jobs);
    expect(groups.size() == 5 && groups[0].jobs == std::vector<unsigned>{0, 1},
           "only unused identifiers differ; stage, source, live defines and order matter");
    auto separate = [&](const std::string& code, const std::string& define) {
        return group_launch_jobs({make(code, {}), make(code, {define})}).size() == 2;
    };
    expect(separate("#ifdef FEAT\\\nURE\n#endif", "FEATURE") &&
           separate("FEAT\\\r\nURE", "FEATURE"), "continued identifiers are live");
    expect(separate("#define F(a,b) a##b", "AB") && separate("#define F(a,b) a#\\\n#b", "AB") &&
           separate("# include <file>", "X") && separate("main", "X=1") &&
           separate("main", "X(Y)") && separate("main", ""), "ambiguous inputs stay separate");
    const auto gxp = minimal_valid_gxp();
    const auto second = jobs[1].key;
    const auto checkpoint = encode_cache_pack({{second, wrap_entry(second, "v1", gxp)}});
    restore_launch_groups(jobs, groups, checkpoint, "v2");
    expect(groups.front().gxp.empty(), "do not reuse another compiler's checkpoint");
    auto broken = checkpoint;
    broken.back() ^= 1;
    restore_launch_groups(jobs, groups, broken, "v1");
    expect(groups.front().gxp.empty(), "corrupt checkpoint entry rejected");
    restore_launch_groups(jobs, groups, checkpoint, "v1");
    expect(groups.front().gxp == gxp && groups.back().gxp.empty(),
           "a verified non-leading key restores the whole group, leaving unrelated jobs pending");
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> entries;
    for (auto i : groups.front().jobs)
        entries.emplace_back(jobs[i].key, wrap_entry(jobs[i].key, "v1", groups.front().gxp));
    std::string why;
    expect(valid_launch_pack({jobs[0], jobs[1]}, encode_cache_pack(entries), "v1", why),
           "each member is published with its own key");
}

void test_compact_launch_jobs() {
    const std::string src = "#if ENABLE\nfloat4 main() : COLOR { return 1; }\n#endif";
    std::vector<CgCompileJob> jobs;
    auto add = [&](std::vector<std::string> defs) {
        auto key = cache_key(Stage::Fragment, src, defs);
        jobs.push_back({key, Stage::Fragment, "label", src, std::move(defs)});
    };
    add({"ENABLE"});
    add({"UNUSED", "ENABLE"});
    add({});
    add({"OTHER"});
    const auto bin = encode_launch_jobs(jobs);
    std::vector<CgCompileJob> decoded;
    LaunchAliases aliases;
    std::string why;
    expect(!decode_cg_jobs(bin.data(), bin.size(), decoded, why), "offline compiler refuses aliases");
    expect(decode_cg_jobs(bin.data(), bin.size(), decoded, why, &aliases), "compact launch list decodes");
    expect(decoded.size() == 2 && aliases.size() == 2, "one job per equivalent group");
    if (decoded.size() != 2) return;
    expect(decoded[0].text() == src && &decoded[0].text() == &decoded[1].text(), "source shared across groups");
    for (size_t i = 0; i < jobs.size(); ++i) {
        const auto& rep = decoded[i / 2];
        expect(launch_key(aliases, jobs[i].key) == cache_key(rep.stage, rep.text(), rep.defines),
               "original cache keys resolve to their representative");
    }
    const auto gxp = minimal_valid_gxp();
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> entries;
    for (const auto& job : decoded) entries.emplace_back(job.key, wrap_entry(job.key, "v1", gxp));
    const auto pack = encode_cache_pack(entries);
    expect(valid_launch_pack(decoded, pack, "v1", why), "compact cache covers the whole launch list");
    expect(!valid_launch_pack(decoded, pack, "v2", why), "compact cache checks compiler identity");
    for (size_t n = 0; n < bin.size(); ++n)
        expect(!decode_cg_jobs(bin.data(), n, decoded, why, &aliases), "truncated compact list rejected");
    auto damaged = bin;
    damaged[16 + 4 + src.size() + 9 + 4 + 5] = 1;
    expect(!decode_cg_jobs(damaged.data(), damaged.size(), decoded, why, &aliases), "invalid source index rejected");
    damaged = bin;
    std::memcpy(damaged.data() + damaged.size() - 8, &jobs[0].key, 8);
    expect(!decode_cg_jobs(damaged.data(), damaged.size(), decoded, why, &aliases), "alias cannot hide a job");
    damaged = bin;
    std::memcpy(damaged.data() + damaged.size() - 8, &jobs[1].key, 8);
    expect(!decode_cg_jobs(damaged.data(), damaged.size(), decoded, why, &aliases), "duplicate alias rejected");
    const auto old = encode_cg_jobs(jobs);
    expect(decode_cg_jobs(old.data(), old.size(), decoded, why, &aliases) && aliases.empty() &&
               decoded.size() == jobs.size() && decoded.front().text() == src, "legacy launch list still works");
}

void test_launch_pack() {
    std::vector<CgCompileJob> jobs{sprite_grid_job(), sprite_alpha_job()};
    const auto gxp = minimal_valid_gxp();
    auto entry = [&](const CgCompileJob& j) { return std::make_pair(j.key, wrap_entry(j.key, "compiler", gxp)); };
    auto pack = encode_cache_pack({entry(jobs[0]), entry(jobs[1])});
    std::string why;
    expect(valid_launch_pack(jobs, pack, "compiler", why), "warm launch accepts a complete pack");
    expect(valid_launch_pack(jobs, pack, "", why), "complete pack works without installed compiler");
    expect(!valid_launch_pack(jobs, pack, "updated", why), "compiler change invalidates pack");
    expect(!valid_launch_pack(jobs, encode_cache_pack({entry(jobs[0])}), "compiler", why), "partial pack");
    jobs[1] = sprite_grid_base_job();
    expect(!valid_launch_pack(jobs, pack, "compiler", why), "changed key with same count invalidates pack");
    jobs[1] = sprite_alpha_job();
    pack.back() ^= 1;
    expect(!valid_launch_pack(jobs, pack, "compiler", why), "damage to one shader invalidates pack");
    pack.resize(12);
    expect(!valid_launch_pack(jobs, pack, "compiler", why), "interrupted pack write");
}

void test_options_and_keys() {
    expect(compile_options_text() == radical::render::kCgCompileOptions,
           "compile_options_text matches render::kCgCompileOptions");

    const uint64_t k_vs = cache_key(Stage::Vertex, kClearVertexCg, {});
    const uint64_t k_fs = cache_key(Stage::Fragment, kClearVertexCg, {});
    const uint64_t k_def = cache_key(Stage::Vertex, kClearVertexCg, {"FOO"});
    const uint64_t k_same = cache_key(Stage::Vertex, kClearVertexCg, {});
    expect(k_vs == k_same, "cache_key is deterministic");
    expect(k_vs != k_fs, "cache_key distinguishes vertex vs fragment");
    expect(k_vs != k_def, "cache_key includes defines");
    expect(cache_filename(k_vs).size() == 20 && cache_filename(k_vs).substr(16) == ".gxp",
           "cache_filename formats 16-hex + .gxp");
}

void test_wrap_unwrap_and_identity() {
    const std::vector<uint8_t> gxp = minimal_valid_gxp();
    const uint64_t key = cache_key(Stage::Vertex, kClearVertexCg, {});
    const std::string id_build = "ur0:data/libshacccg.suprx size=1234 mtime=2026-01-01 00:00:00.000000";
    const std::string id_console = "ur0:data/libshacccg.suprx size=1234 mtime=2025-05-05 12:34:56.000000";
    const std::vector<uint8_t> entry = wrap_entry(key, id_build, gxp);

    std::vector<uint8_t> out;
    std::string why;
    expect(unwrap_entry(entry, key, id_build, /*check_identity=*/true, out, why) && out == gxp,
           "runtime cache entry passes with matching compiler identity");
    expect(!unwrap_entry(entry, key, id_console, /*check_identity=*/true, out, why),
           "runtime cache entry rejects differing compiler identity");
    expect(unwrap_entry(entry, key, id_console, /*check_identity=*/false, out, why) && out == gxp,
           "pre-compiled VPK entry accepts differing mtime while verifying magic/schema/key/checksum/GXP");

    // Key mismatch must still be rejected even when check_identity is false.
    expect(!unwrap_entry(entry, key ^ 1, id_console, /*check_identity=*/false, out, why),
           "pre-compiled entry still rejects mismatched key");

    // Bit flip in GXP payload must fail checksum.
    std::vector<uint8_t> bad = entry;
    bad.back() ^= 0x55;
    expect(!unwrap_entry(bad, key, id_build, /*check_identity=*/false, out, why),
           "corrupted GXP payload fails checksum");

    // Corrupt GXP header (invalid magic inside payload) fails validate_gxp even with valid RGXC checksum.
    std::vector<uint8_t> bad_gxp = gxp;
    bad_gxp[0] = 'X';
    const std::vector<uint8_t> bad_entry = wrap_entry(key, id_build, bad_gxp);
    expect(!unwrap_entry(bad_entry, key, id_build, /*check_identity=*/false, out, why),
           "invalid GXP blob fails validate_gxp");
}

void test_cg_jobs_roundtrip() {
    std::vector<CgCompileJob> jobs;
    const auto& replay = sprite_alpha_job();
    expect(replay.stage == Stage::Fragment && replay.defines.empty() &&
               replay.key == cache_key(replay.stage, replay.source, replay.defines) &&
               replay.key == 0x36551f9c67554d63ull,
           "export and optional sprite alpha lookup use the verified no-defines fragment key");
    jobs.push_back(replay);
    const auto& grid = sprite_grid_job();
    expect(grid.stage == Stage::Fragment && grid.defines.empty() &&
               grid.key == cache_key(grid.stage, grid.source, grid.defines) &&
               grid.key == 0x5876734d3961d9c0ull,
           "sprite light grid uses the offline fragment key");
    jobs.push_back(grid);
    const auto& grid_base = sprite_grid_base_job();
    expect(grid_base.stage == Stage::Fragment && grid_base.defines.empty() &&
               grid_base.key == cache_key(grid_base.stage, grid_base.source, grid_base.defines) &&
               grid_base.key != grid.key && grid_base.key != replay.key,
           "fused sprite light grid uses a distinct no-defines fragment key");
    jobs.push_back(grid_base);
    {
        CgCompileJob j;
        j.stage = Stage::Vertex;
        j.label = "Sprites/Default pass 0 vs";
        j.source = kClearVertexCg;
        j.defines = {"PIXELSNAP_ON", "HAS__Color"};
        j.key = cache_key(j.stage, j.source, j.defines);
        jobs.push_back(std::move(j));
    }
    {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<gxm-clear> fragment";
        j.source = kClearFragmentCg;
        j.key = cache_key(j.stage, j.source, j.defines);
        jobs.push_back(std::move(j));
    }
    const std::vector<uint8_t> encoded = encode_cg_jobs(jobs);
    std::vector<CgCompileJob> decoded;
    std::string why;
    expect(decode_cg_jobs(encoded.data(), encoded.size(), decoded, why), "decode_cg_jobs succeeds");
    expect(decoded.size() == jobs.size(), "decoded job count matches");
    if (decoded.size() == jobs.size()) {
        for (size_t i = 0; i < jobs.size(); i++) {
            expect(decoded[i].key == jobs[i].key && decoded[i].stage == jobs[i].stage &&
                       decoded[i].label == jobs[i].label && decoded[i].source == jobs[i].source &&
                       decoded[i].defines == jobs[i].defines,
                   "decoded job matches encoded fields exactly");
        }
    }
    expect(!decode_cg_jobs(encoded.data(), encoded.size() - 1, decoded, why), "truncated RCGJ bundle is rejected");
    std::vector<uint8_t> bad_magic = encoded;
    bad_magic[0] = 'X';
    expect(!decode_cg_jobs(bad_magic.data(), bad_magic.size(), decoded, why), "bad RCGJ magic is rejected");
}

void test_cache_pack_roundtrip() {
    const std::vector<uint8_t> gxp = minimal_valid_gxp();
    const uint64_t k1 = cache_key(Stage::Vertex, kClearVertexCg, {});
    const uint64_t k2 = cache_key(Stage::Fragment, kClearFragmentCg, {});
    const std::vector<uint8_t> e1 = wrap_entry(k1, "vita3k", gxp);
    const std::vector<uint8_t> e2 = wrap_entry(k2, "vita3k", gxp);
    // Pass out of key order to verify encode_cache_pack sorts by key.
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> items;
    if (k1 < k2) {
        items.push_back({k2, e2});
        items.push_back({k1, e1});
    } else {
        items.push_back({k1, e1});
        items.push_back({k2, e2});
    }
    const std::vector<uint8_t> pack = encode_cache_pack(items);
    std::vector<CachePackEntry> index;
    std::string why;
    expect(parse_cache_pack_index(pack.data(), pack.size(), pack.size(), index, why), "parse_cache_pack_index succeeds");
    expect(index.size() == 2, "cache pack index has 2 entries");
    const CachePackEntry* f1 = find_in_cache_pack(index, k1);
    const CachePackEntry* f2 = find_in_cache_pack(index, k2);
    expect(f1 != nullptr && f2 != nullptr && find_in_cache_pack(index, k1 ^ 1) == nullptr,
           "find_in_cache_pack locates present keys and rejects missing keys");
    if (f1 && f2) {
        std::vector<uint8_t> slice(pack.begin() + ptrdiff_t(f1->offset),
                                   pack.begin() + ptrdiff_t(f1->offset + f1->size));
        std::vector<uint8_t> out;
        expect(unwrap_entry(slice, k1, "other", /*check_identity=*/false, out, why) && out == gxp,
               "unwrapping a slice from RGXP cache pack succeeds");
    }
    expect(!parse_cache_pack_index(pack.data(), 10, pack.size(), index, why), "truncated RGXP header rejected");

    // Streaming header + index-only slice tests (for packs > 1 MiB where only the prefix is read into RAM).
    size_t index_bytes = 0;
    expect(parse_cache_pack_header(pack.data(), 12, pack.size(), index_bytes, why) && index_bytes == 12 + 2 * 16,
           "parse_cache_pack_header computes index prefix size from 12-byte header");
    const size_t valid_index_bytes = index_bytes;
    std::vector<CachePackEntry> stream_index;
    expect(parse_cache_pack_index(pack.data(), valid_index_bytes, pack.size(), stream_index, why) &&
               stream_index.size() == 2 && find_in_cache_pack(stream_index, k1) != nullptr &&
               find_in_cache_pack(stream_index, k2) != nullptr,
           "parse_cache_pack_index accepts index-only prefix with full total_file_size");

    // Empty pack (count == 0) is accepted cleanly.
    const std::vector<uint8_t> empty_pack = encode_cache_pack({});
    expect(parse_cache_pack_header(empty_pack.data(), empty_pack.size(), empty_pack.size(), index_bytes, why) &&
               index_bytes == 12 &&
               parse_cache_pack_index(empty_pack.data(), empty_pack.size(), empty_pack.size(), stream_index, why) &&
               stream_index.empty(),
           "empty RGXP pack (count == 0) parses cleanly");

    // Header validation rejects bad magic, bad version, oversized count (> 65536), and truncated total_file_size.
    auto bad = pack;
    bad[0] = 'X';
    expect(!parse_cache_pack_header(bad.data(), 12, bad.size(), index_bytes, why), "bad RGXP magic rejected");
    bad = pack;
    bad[4] = 99;
    expect(!parse_cache_pack_header(bad.data(), 12, bad.size(), index_bytes, why), "bad RGXP version rejected");
    bad = pack;
    bad[8] = 1; bad[9] = 0; bad[10] = 1; bad[11] = 0;  // 65537 > kMaxPackEntries
    expect(!parse_cache_pack_header(bad.data(), 12, 10ull * 1024 * 1024, index_bytes, why),
           "RGXP count > 65536 rejected");
    expect(!parse_cache_pack_header(pack.data(), 12, valid_index_bytes - 1, index_bytes, why),
           "RGXP index extending past total_file_size rejected");

    // Corrupt index entries (duplicate/unsorted keys, offset < index_end, offset + size overflow) reject and clear out.
    bad = pack;
    std::memcpy(bad.data() + 12 + 16, bad.data() + 12, 8);  // duplicate key on entry 1
    expect(!parse_cache_pack_index(bad.data(), valid_index_bytes, bad.size(), stream_index, why) && stream_index.empty(),
           "duplicate RGXP key rejected and clears output index");

    bad = pack;
    bad[12 + 8] = 0; bad[12 + 9] = 0; bad[12 + 10] = 0; bad[12 + 11] = 0;  // offset 0 < index_end
    expect(!parse_cache_pack_index(bad.data(), valid_index_bytes, bad.size(), stream_index, why) && stream_index.empty(),
           "RGXP entry overlapping header/index rejected and clears output index");

    bad = pack;
    bad[12 + 8] = 0xf0; bad[12 + 9] = 0xff; bad[12 + 10] = 0xff; bad[12 + 11] = 0xff;  // offset = 0xfffffff0
    bad[12 + 12] = 0x20; bad[12 + 13] = 0; bad[12 + 14] = 0; bad[12 + 15] = 0;         // size = 0x20 -> wraps uint32
    expect(!parse_cache_pack_index(bad.data(), valid_index_bytes, bad.size(), stream_index, why) && stream_index.empty(),
           "RGXP uint32 offset+size wraparound rejected cleanly");
}

void test_optional_sprite_pack(uint64_t key) {
    const auto gxp = minimal_valid_gxp();
    const auto clear = cache_key(Stage::Fragment, kClearFragmentCg, {});
    const auto clear_entry = wrap_entry(clear, "offline", gxp);
    const auto old = encode_cache_pack({{clear, clear_entry}});
    std::vector<CachePackEntry> index;
    std::string why;
    expect(parse_cache_pack_index(old.data(), old.size(), old.size(), index, why) &&
               !find_in_cache_pack(index, key) && find_in_cache_pack(index, clear),
           "a pack without the optional sprite fragment job still provides the clear shader");
    const auto pack = encode_cache_pack({{clear, clear_entry}, {key, wrap_entry(key, "offline", gxp)}});
    expect(parse_cache_pack_index(pack.data(), pack.size(), pack.size(), index, why), "sprite fragment pack parses");
    const auto* entry = find_in_cache_pack(index, key);
    expect(entry != nullptr, "sprite fragment job can be found by its exported key");
    if (!entry) return;
    std::vector<uint8_t> bytes(pack.begin() + entry->offset, pack.begin() + entry->offset + entry->size);
    std::vector<uint8_t> out;
    expect(unwrap_entry(bytes, key, {}, false, out, why) && out == gxp, "sprite fragment program survives RGXP roundtrip");
    bytes.back() ^= 1;
    expect(!unwrap_entry(bytes, key, {}, false, out, why) && !why.empty(),
           "corrupt sprite fragment entry reports a reason");
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_options_and_keys();
    test_launch_groups();
    test_compact_launch_jobs();
    test_launch_pack();
    test_wrap_unwrap_and_identity();
    test_cg_jobs_roundtrip();
    test_cache_pack_roundtrip();
    test_optional_sprite_pack(sprite_alpha_job().key);
    test_optional_sprite_pack(sprite_grid_job().key);
    test_optional_sprite_pack(sprite_grid_base_job().key);
    {
        const CgCompileJob* legacy[] = {
            &legacy_prepass_vertex_job(),
            &legacy_prepass_fragment_job(),
            &legacy_prepass_copy_fragment_job(),
            &legacy_prepass_unshadowed_fragment_job(),
            &legacy_shadow_caster_vertex_job(),
            &legacy_shadow_depth_fragment_job(),
            &legacy_shadow_cutout_vertex_job(),
            &legacy_shadow_cutout_fragment_job(),
        };
        const Stage expected_stages[] = {Stage::Vertex, Stage::Fragment, Stage::Fragment, Stage::Fragment,
                                         Stage::Vertex, Stage::Fragment, Stage::Vertex,   Stage::Fragment};
        for (size_t i = 0; i < 8; ++i) {
            const CgCompileJob& j = *legacy[i];
            expect(j.stage == expected_stages[i] && j.defines.empty() && !j.source.empty() &&
                       j.key == cache_key(j.stage, j.source, j.defines),
                   "legacy deferred/shadow Cg job matches its stage, source, and cache_key");
            for (size_t k = 0; k < i; ++k) {
                expect(j.key != legacy[k]->key, "legacy deferred/shadow Cg jobs have distinct cache keys");
            }
            test_optional_sprite_pack(j.key);
        }
        // Keep Vita legacy deferred fragment shaders free of dynamic loops/breaks/continues:
        // SceShaccCg turns them into unstructured USSE `br` instructions that Vita3K rejects and crashes on.
        const std::string& frag = legacy_prepass_fragment_job().source;
        const std::string& copy_frag = legacy_prepass_copy_fragment_job().source;
        const std::string& unsh_frag = legacy_prepass_unshadowed_fragment_job().source;
        for (const std::string* src : {&frag, &copy_frag, &unsh_frag}) {
            expect(src->find("for (") == std::string::npos && src->find("break;") == std::string::npos &&
                       src->find("continue;") == std::string::npos,
                   "legacy prepass fragment Cg stays loop/break/continue-free for Vita3K & SGX543");
        }
        // Copy-normals fragment must stay 1-sampler (no depth/shadow samplers); unshadowed must stay 2-sampler.
        expect(copy_frag.find("uniform sampler2D normals;") != std::string::npos &&
                   copy_frag.find("depths") == std::string::npos &&
                   copy_frag.find("shadowMap") == std::string::npos &&
                   copy_frag.find("spotMap") == std::string::npos &&
                   copy_frag.find("pointMap") == std::string::npos,
               "legacy prepass copy-normals Cg uses only the normals sampler");
        expect(unsh_frag.find("uniform sampler2D normals;") != std::string::npos &&
                   unsh_frag.find("uniform sampler2D depths;") != std::string::npos &&
                   unsh_frag.find("shadowMap") == std::string::npos &&
                   unsh_frag.find("spotMap") == std::string::npos &&
                   unsh_frag.find("pointMap") == std::string::npos &&
                   unsh_frag.find("f1tex2D(depths") != std::string::npos,
               "legacy prepass unshadowed Cg omits shadow maps and samples depths with f1tex2D");
        // Real SGX543 TPU outputs 1-component F32 for X8U24_SD depth and F32_R shadow maps; untyped
        // tex2D() unpacks U8N4 mantissa bytes on real Vita hardware. Enforce f1tex2D.
        expect(frag.find("f1tex2D(depths") != std::string::npos &&
                   frag.find("f1tex2D(map") != std::string::npos,
               "legacy prepass shadowed Cg uses f1tex2D for depth and shadow map fetches");
        // SceShaccCg (SDK 3.0.0) miscompiles `int tile` + `(tile == 1 || tile == 3) ? 1.0 : 0.0`,
        // inverting cascade 0 and cascade 1 tile X offsets on Vita. Keep explicit float2 tileOff branches.
        expect(frag.find("tile == 1 || tile == 3") == std::string::npos &&
                   frag.find("int tile") == std::string::npos &&
                   frag.find("tileOff = float2(0.0, 0.0)") != std::string::npos &&
                   frag.find("tileOff = float2(1.0, 0.0)") != std::string::npos &&
                   frag.find("tileOff = float2(0.0, 1.0)") != std::string::npos &&
                   frag.find("tileOff = float2(1.0, 1.0)") != std::string::npos,
               "legacy prepass fragment Cg uses explicit float2 cascade tile offsets (avoids SceShaccCg ternary bug)");
        // Precomputed 4-tap PCF base UV, no redundant pixel/viewport.zw divide, and no FP16 subnormal 1e-6 guards.
        expect(frag.find("float2 uv0 = (p + 0.5) * invSize;") != std::string::npos &&
                   frag.find("pixel / viewport.zw") == std::string::npos &&
                   unsh_frag.find("pixel / viewport.zw") == std::string::npos &&
                   frag.find("half(1e-6)") == std::string::npos &&
                   unsh_frag.find("half(1e-6)") == std::string::npos,
               "legacy prepass fragments precompute PCF uv0, avoid pixel/viewport.zw divide, and avoid FP16 subnormals");
        // Shadow caster VS supports MVP-only fast path (shadowBias.w > 0.5), cutout VS applies cutoutSt so
        // cutout FS is a non-dependent half4 sample, and depth FS returns half4.
        const std::string& caster_vs = legacy_shadow_caster_vertex_job().source;
        const std::string& depth_fs = legacy_shadow_depth_fragment_job().source;
        const std::string& cutout_vs = legacy_shadow_cutout_vertex_job().source;
        const std::string& cutout_fs = legacy_shadow_cutout_fragment_job().source;
        expect(caster_vs.find("shadowBias.w > 0.5") != std::string::npos &&
                   depth_fs.find("half4 main()") != std::string::npos &&
                   cutout_vs.find("texcoord * cutoutSt.xy + cutoutSt.zw") != std::string::npos &&
                   cutout_fs.find("uniform float4 st;") == std::string::npos &&
                   cutout_fs.find("half4 main(") != std::string::npos &&
                   cutout_fs.find("(half)tex2D(mainTex, uv).a") != std::string::npos,
               "legacy shadow shaders use MVP-only fast path, VS cutout ST transform, and half4 fragment outputs");
    }
    std::printf("gxp cache: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
