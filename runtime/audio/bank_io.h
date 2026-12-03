// Handle-verified sandboxed audio bank file opener.
//
// Resolves a relative or absolute bank path against the game's allowed data directories
// (StreamingAssets first, then data_dir), opens the first existing file, verifies on the
// opened OS handle that its resolved real path stays strictly inside the canonical allowed
// roots (blocking symlinks, directory junctions, UNC escapes, and non-regular files), and
// wraps it in a SharedFile whose Reopen callback re-verifies both containment and OS file
// identity (volume serial + file index on Windows, dev + ino on POSIX, and byte size).
#pragma once

#include <memory>
#include <string>

#include "audio/decoder.h"

namespace radical::audio {

struct SandboxedBankFile {
    std::shared_ptr<SharedFile> file;
    std::string canonical_path;  // resolved real path of the opened handle
    std::string cache_key;       // canonical key (case-folded on Windows)
};

// Opens `raw_path` strictly within `streaming_assets_dir` (checked first) or `data_dir`.
// Returns false and populates `*error` if the path is invalid, missing, resolves outside the
// allowed roots (including via symlinks/junctions), or cannot be opened as a regular file.
bool open_sandboxed_bank(const std::string& raw_path, const std::string& streaming_assets_dir,
                         const std::string& data_dir, SandboxedBankFile& out, std::string* error = nullptr);

}  // namespace radical::audio
