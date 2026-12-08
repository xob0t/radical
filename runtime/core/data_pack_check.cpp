#include "core/data_pack_check.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace radical::data_pack_check {

namespace {

constexpr size_t kMaxMetaBytes = 4u * 1024u * 1024u;  // .radical-stage.json cap

std::string trim_ascii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) a++;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) b--;
    return s.substr(a, b - a);
}

std::string short_hex(const std::string& h) { return h.size() > 16 ? h.substr(0, 16) : h; }

// Reads a small file whole. Returns false if the file does not exist or cannot be read.
bool read_small_file(const std::string& path, size_t max_bytes, std::string& out, bool& exists) {
    exists = false;
    out.clear();
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    exists = true;
    char buf[4096];
    for (;;) {
        const size_t n = std::fread(buf, 1, sizeof buf, f);
        if (n > 0) {
            if (out.size() + n > max_bytes) {
                std::fclose(f);
                return false;
            }
            out.append(buf, n);
        }
        if (n < sizeof buf) {
            const bool err = std::ferror(f) != 0;
            std::fclose(f);
            return !err;
        }
    }
}

// Extracts the first non-empty line from a text marker file like `.radical-stage`.
std::string first_non_empty_line(const std::string& text) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::string line = trim_ascii(text.substr(pos, nl - pos));
        if (!line.empty()) return line;
        pos = nl + 1;
    }
    return {};
}

// Minimal JSON string-field extractor for top-level `"key": "value"` in `.radical-stager` and `.radical-stage.json`
// (depth == 1 object members only, so nested entries inside `"files": [...]` are ignored).
bool extract_top_level_json_string(const std::string& json, const char* key, std::string& out) {
    out.clear();
    const size_t key_len = std::strlen(key);
    int depth = 0;
    size_t i = 0;
    const size_t n = json.size();

    auto skip_ws = [&]() {
        while (i < n && std::isspace(static_cast<unsigned char>(json[i]))) i++;
    };
    auto read_string = [&](std::string& dst) -> bool {
        if (i >= n || json[i] != '"') return false;
        i++;
        dst.clear();
        while (i < n) {
            const char c = json[i++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i >= n) return false;
                const char esc = json[i++];
                switch (esc) {
                    case '"': case '\\': case '/': dst.push_back(esc); break;
                    case 'b': dst.push_back('\b'); break;
                    case 'f': dst.push_back('\f'); break;
                    case 'n': dst.push_back('\n'); break;
                    case 'r': dst.push_back('\r'); break;
                    case 't': dst.push_back('\t'); break;
                    default: dst.push_back(esc); break;
                }
            } else {
                dst.push_back(c);
            }
        }
        return false;
    };

    while (i < n) {
        const char c = json[i];
        if (c == '{' || c == '[') {
            depth++;
            i++;
        } else if (c == '}' || c == ']') {
            depth--;
            i++;
        } else if (c == '"') {
            std::string tok;
            if (!read_string(tok)) return false;
            if (depth == 1) {
                skip_ws();
                if (i < n && json[i] == ':') {
                    i++;
                    skip_ws();
                    if (tok.size() == key_len && tok == key) {
                        return read_string(out);
                    }
                }
            }
        } else {
            i++;
        }
    }
    return false;
}

std::string join_path(const std::string& dir, const char* name) {
    if (dir.empty()) return name;
    if (dir.back() == '/' || dir.back() == '\\') return dir + name;
    return dir + "/" + name;
}

}  // namespace

bool parse_sha256_hex(const std::string& raw, std::string& normalized_out) {
    normalized_out.clear();
    const std::string s = trim_ascii(raw);
    if (s.size() != 64) return false;
    std::string norm;
    norm.reserve(64);
    for (char c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        norm.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    normalized_out = std::move(norm);
    return true;
}

bool allow_mismatch_env() {
    const char* e = std::getenv("RADICAL_ALLOW_DATA_MISMATCH");
    return e && std::strcmp(e, "1") == 0;
}

std::string format_player_error(const std::string& detail) {
    if (detail.empty()) return kMismatchHeadline;
    return std::string(kMismatchHeadline) + "\n\n" + detail;
}

std::string Result::player_message() const { return format_player_error(detail); }

Result verify(const Expect& expect) {
    Result r;

    std::string want_stage;
    if (!expect.stage_sha256.empty() && !parse_sha256_hex(expect.stage_sha256, want_stage)) {
        r.ok = false;
        r.detail = "configured data_stage_sha256 is not 64 hex digits";
        return r;
    }
    std::string want_subst;
    if (!expect.texture_subst_sha256.empty() && !parse_sha256_hex(expect.texture_subst_sha256, want_subst)) {
        r.ok = false;
        r.detail = "configured texture_subst_sha256 is not 64 hex digits";
        return r;
    }

    auto fail_mismatch = [&](const std::string& reason) -> Result {
        if (expect.allow_mismatch) {
            r.ok = true;
            r.bypassed = true;
            r.detail = reason;
            return r;
        }
        r.ok = false;
        r.bypassed = false;
        r.detail = reason;
        return r;
    };

    // Inspect on-device staging metadata inside data_dir (if data_dir is provided).
    std::string stage_digest;
    std::string stager_digest;
    if (!expect.data_dir.empty()) {
        std::string raw;
        bool exists = false;
        if (read_small_file(join_path(expect.data_dir, ".radical-stage"), 4096, raw, exists)) {
            const std::string first = first_non_empty_line(raw);
            if (!first.empty()) {
                if (!parse_sha256_hex(first, stage_digest)) {
                    return fail_mismatch(".radical-stage does not contain a valid SHA-256 digest");
                }
            }
        } else if (exists) {
            return fail_mismatch(".radical-stage could not be read");
        }

        raw.clear();
        exists = false;
        if (read_small_file(join_path(expect.data_dir, ".radical-stager"), 4096, raw, exists)) {
            std::string d;
            if (extract_top_level_json_string(raw, "digest", d) && !d.empty()) {
                if (!parse_sha256_hex(d, stager_digest)) {
                    return fail_mismatch(".radical-stager digest is not a valid SHA-256");
                }
            }
        }

        if (!stage_digest.empty() && !stager_digest.empty() && stage_digest != stager_digest) {
            return fail_mismatch("metadata mismatch: .radical-stage (" + short_hex(stage_digest) +
                                 ") != .radical-stager (" + short_hex(stager_digest) + ")");
        }
        if (stage_digest.empty()) stage_digest = stager_digest;

        raw.clear();
        exists = false;
        if (read_small_file(join_path(expect.data_dir, ".radical-stage.json"), kMaxMetaBytes, raw, exists)) {
            std::string json_digest_raw, json_digest;
            if (!extract_top_level_json_string(raw, "digest", json_digest_raw) ||
                !parse_sha256_hex(json_digest_raw, json_digest)) {
                return fail_mismatch(".radical-stage.json is missing a valid digest");
            }
            if (!stage_digest.empty() && json_digest != stage_digest) {
                return fail_mismatch("metadata mismatch: .radical-stage (" + short_hex(stage_digest) +
                                     ") != .radical-stage.json (" + short_hex(json_digest) + ")");
            }
            if (stage_digest.empty()) stage_digest = json_digest;
        } else if (exists) {
            return fail_mismatch(".radical-stage.json could not be read");
        }
    }

    if (!want_stage.empty()) {
        if (stage_digest.empty()) {
            return fail_mismatch("staged data has no .radical-stage digest (build expects " + short_hex(want_stage) +
                                 ")");
        }
        if (stage_digest != want_stage) {
            return fail_mismatch("staged data digest " + short_hex(stage_digest) + " != build expected " +
                                 short_hex(want_stage));
        }
    }

    if (!want_subst.empty()) {
        std::string have_subst;
        if (expect.actual_texture_subst_sha256.empty()) {
            return fail_mismatch("no texture substitution pack loaded (build expects " + short_hex(want_subst) + ")");
        }
        if (!parse_sha256_hex(expect.actual_texture_subst_sha256, have_subst) || have_subst != want_subst) {
            return fail_mismatch("texture substitution pack " + short_hex(expect.actual_texture_subst_sha256) +
                                 " != build expected " + short_hex(want_subst));
        }
    }

    return r;
}

}  // namespace radical::data_pack_check
