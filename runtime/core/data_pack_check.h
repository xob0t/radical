// On-device boot-time verification of staged Unity data and texture packs against the digests recorded for a build.
// Pure C++ (no platform SDK dependencies) so the Vita host's boot check is unit-tested on PC/Linux.
#pragma once

#include <string>

namespace radical::data_pack_check {

// Player-facing headline shown on screen (SceMsgDialog on PS Vita) and logged on boot mismatch.
constexpr const char* kMismatchHeadline = "staged data doesn't match this build, re-stage";

struct Expect {
    std::string data_dir;
    // Optional 64-hex expected `.radical-stage` digest (empty = not pinned by this build).
    std::string stage_sha256;
    // Optional 64-hex expected texture substitution manifest SHA-256 (empty = not pinned by this build).
    std::string texture_subst_sha256;
    // Actual SHA-256 of the opened texture substitution manifest (empty if none is open).
    std::string actual_texture_subst_sha256;
    // Dev/test escape hatch (RADICAL_ALLOW_DATA_MISMATCH=1): warn instead of failing on digest/metadata mismatch.
    // Malformed expected hex in configuration still fails.
    bool allow_mismatch = false;
};

struct Result {
    bool ok = true;
    bool bypassed = false;
    std::string detail;  // non-empty when !ok or bypassed

    std::string player_message() const;
};

// Validates and normalizes a 64-character hex SHA-256 string (trimming ASCII whitespace and lowercasing).
bool parse_sha256_hex(const std::string& raw, std::string& normalized_out);

// Checks RADICAL_ALLOW_DATA_MISMATCH=1.
bool allow_mismatch_env();

// Formats kMismatchHeadline with optional technical detail for the on-screen dialog and log.
std::string format_player_error(const std::string& detail);

// Verifies staged data metadata (.radical-stage / .radical-stager / .radical-stage.json) and pinned digests.
Result verify(const Expect& expect);

}  // namespace radical::data_pack_check
