// Unit tests for runtime/core/data_pack_check.{h,cpp}: on-device boot-time staged data & texture-pack verification.
#include "core/data_pack_check.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include "test_runner.h"

namespace fs = std::filesystem;
using namespace radical::data_pack_check;

namespace {

int g_failed = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        g_failed++;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void write_file(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
}

const std::string kDigestA = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
const std::string kDigestB = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
const std::string kDigestC = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

// A folder of this process's own (the callers remove it): two ctest runs at once never share one.
fs::path make_temp_dir(const char* name) {
    static int seq = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path dir = fs::temp_directory_path() / (std::string("radical_data_pack_check_") + name + "_" +
                                                std::to_string(stamp) + "_" + std::to_string(seq++));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

void test_hex_parsing() {
    std::string norm;
    CHECK(parse_sha256_hex(kDigestA, norm));
    CHECK(norm == kDigestA);
    CHECK(parse_sha256_hex("  0123456789ABCDEF0123456789abcdef0123456789ABCDEF0123456789abcdef\r\n", norm));
    CHECK(norm == kDigestA);
    CHECK(!parse_sha256_hex("", norm));
    CHECK(!parse_sha256_hex("0123", norm));
    CHECK(!parse_sha256_hex(kDigestA + "0", norm));
    CHECK(!parse_sha256_hex("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz", norm));
}

void test_unpinned_clean_and_metadata_consistency() {
    const fs::path dir = make_temp_dir("meta");
    write_file(dir / ".radical-stage", kDigestA + "\n");
    write_file(dir / ".radical-stager", "{\"owner\": \"rubinite\", \"digest\": \"" + kDigestA + "\"}\n");
    write_file(dir / ".radical-stage.json",
               "{\n  \"files\": [{\"name\": \"globalgamemanagers\", \"size\": 10, \"sha256\": \"" + kDigestB +
                   "\"}],\n  \"digest\": \"" + kDigestA + "\"\n}\n");

    // Unpinned check passes when metadata agrees.
    Expect e;
    e.data_dir = dir.string();
    Result r = verify(e);
    CHECK(r.ok);
    CHECK(!r.bypassed);

    // Pinned stage + subst match passes.
    e.stage_sha256 = kDigestA;
    e.texture_subst_sha256 = kDigestB;
    e.actual_texture_subst_sha256 = kDigestB;
    r = verify(e);
    CHECK(r.ok);
    CHECK(!r.bypassed);

    // Tampered .radical-stager fails even when unpinned.
    write_file(dir / ".radical-stager", "{\"owner\": \"rubinite\", \"digest\": \"" + kDigestC + "\"}\n");
    Expect unpinned;
    unpinned.data_dir = dir.string();
    r = verify(unpinned);
    CHECK(!r.ok);
    CHECK(r.detail.find(".radical-stager") != std::string::npos);
    CHECK(r.player_message().rfind(kMismatchHeadline, 0) == 0);

    // Fix .radical-stager, tamper .radical-stage.json digest -> fails.
    write_file(dir / ".radical-stager", "{\"owner\": \"rubinite\", \"digest\": \"" + kDigestA + "\"}\n");
    write_file(dir / ".radical-stage.json", "{\"digest\": \"" + kDigestC + "\", \"files\": []}\n");
    r = verify(unpinned);
    CHECK(!r.ok);
    CHECK(r.detail.find(".radical-stage.json") != std::string::npos);

    std::error_code ec;
    fs::remove_all(dir, ec);
}

void test_pinned_mismatches_and_override() {
    const fs::path dir = make_temp_dir("pin");
    write_file(dir / ".radical-stage", kDigestA + "\n");

    // Stage digest mismatch fails.
    Expect e;
    e.data_dir = dir.string();
    e.stage_sha256 = kDigestB;
    Result r = verify(e);
    CHECK(!r.ok);
    CHECK(!r.bypassed);
    CHECK(r.detail.find("staged data digest") != std::string::npos);
    CHECK(r.player_message().find(kMismatchHeadline) == 0);

    // Dev/test override lets stage mismatch proceed with bypassed=true.
    e.allow_mismatch = true;
    r = verify(e);
    CHECK(r.ok);
    CHECK(r.bypassed);
    CHECK(!r.detail.empty());

    // Missing .radical-stage when pinned fails.
    const fs::path empty_dir = make_temp_dir("empty");
    Expect miss;
    miss.data_dir = empty_dir.string();
    miss.stage_sha256 = kDigestA;
    r = verify(miss);
    CHECK(!r.ok);
    CHECK(r.detail.find("no .radical-stage") != std::string::npos);

    // Texture subst pin mismatch fails, override bypasses.
    Expect subst;
    subst.data_dir = dir.string();
    subst.stage_sha256 = kDigestA;
    subst.texture_subst_sha256 = kDigestB;
    subst.actual_texture_subst_sha256 = kDigestC;
    r = verify(subst);
    CHECK(!r.ok);
    CHECK(r.detail.find("texture substitution pack") != std::string::npos);

    subst.allow_mismatch = true;
    r = verify(subst);
    CHECK(r.ok);
    CHECK(r.bypassed);

    // Missing texture subst when pinned fails.
    Expect subst_missing;
    subst_missing.data_dir = dir.string();
    subst_missing.texture_subst_sha256 = kDigestB;
    r = verify(subst_missing);
    CHECK(!r.ok);
    CHECK(r.detail.find("no texture substitution pack loaded") != std::string::npos);

    // Malformed configured pin ALWAYS fails, even with allow_mismatch=true.
    Expect bad_cfg;
    bad_cfg.data_dir = dir.string();
    bad_cfg.stage_sha256 = "not-a-sha256";
    bad_cfg.allow_mismatch = true;
    r = verify(bad_cfg);
    CHECK(!r.ok);
    CHECK(!r.bypassed);

    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::remove_all(empty_dir, ec);
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_hex_parsing();
    test_unpinned_clean_and_metadata_consistency();
    test_pinned_mismatches_and_override();
    if (g_failed == 0) {
        std::cout << "data_pack_check_test: all checks passed\n";
        return 0;
    }
    std::cerr << "data_pack_check_test: " << g_failed << " check(s) failed\n";
    return 1;
}
