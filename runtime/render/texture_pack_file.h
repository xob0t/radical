// Reading a texture pack's files (render/texture_pack.h): the manifest, and pages by the plain names
// the manifest gives them. Pure file access, no engine state, so it is unit-tested on its own
// (tests/core/texture_pack_manifest_test.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::render::texture_pack {

// Reads `path` (UTF-8) whole, if it is a regular file of at most `limit` bytes. False otherwise.
bool read_whole_file(const std::string& path, size_t limit, std::vector<uint8_t>& out, std::string& why);

// Reads the file `name` in the folder `dir` (UTF-8), which must be a regular file right in that
// folder, of exactly `bytes` bytes. `name` must be a plain file name (no separators, no "." or
// ".."). A symbolic link, junction or other reparse point, a folder or a device is refused without
// following it, so a page can't reach outside the pack's folder. The type and the size are checked
// on the open handle the bytes are then read from, before anything is read or hashed.
bool read_contained_file(const std::string& dir, const std::string& name, uint64_t bytes, std::vector<uint8_t>& out,
                         std::string& why);

}  // namespace radical::render::texture_pack
