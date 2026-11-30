// Reading a texture pack's files (render/texture_pack.h): the manifest, and pages by the plain names
// the manifest gives them, in the folder the manifest was opened in. Pure file access, no engine
// state, so it is unit-tested on its own (tests/core/texture_pack_manifest_test.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::render::texture_pack {

enum class ReadResult {
    Ok,
    Invalid,   // missing, not a regular file right in the folder, the wrong size, a failed read
    NoMemory,  // the buffer for its bytes couldn't be allocated: try again later
};

// A pack's folder, opened once when the pack is opened, and the files in it read through that.
//   - Windows: a handle to the folder, opened without FILE_SHARE_DELETE so the folder can't be
//     renamed or removed while the pack is open, and each file opened relative to that handle
//     (NtCreateFile with RootDirectory). The path isn't looked up again, so a page can't come from
//     another folder that later took the path.
//   - POSIX: a descriptor of the folder, and openat(O_NOFOLLOW) relative to it.
//   - The Vita has no relative opens and no links: files are opened by the folder's path.
// Every file is opened without following a reparse point or link, and its type and size are checked
// on the open handle (or descriptor) its bytes are then read from, before anything is read.
class PackFolder {
public:
    PackFolder() = default;
    ~PackFolder();
    PackFolder(const PackFolder&) = delete;
    PackFolder& operator=(const PackFolder&) = delete;

    // False, with the reason, if `dir` (UTF-8) isn't a folder that can be opened.
    bool open(const std::string& dir, std::string& why);
    void close();
    bool is_open() const;
    const std::string& path() const { return path_; }

    // Reads the file `name` in the folder. `name` must be a plain file name (no separators, no "."
    // or ".."). exact: the file must have exactly `bytes` bytes; otherwise at most `bytes`. A
    // symbolic link, junction or other reparse point, a folder or a device is refused without
    // following it.
    ReadResult read(const std::string& name, uint64_t bytes, bool exact, std::vector<uint8_t>& out, std::string& why) const;

private:
    std::string path_;
#ifdef _WIN32
    void* handle_ = nullptr;
#elif !defined(__vita__)
    int fd_ = -1;
#else
    bool open_ = false;
#endif
};

// Reads `path` (UTF-8) whole, if it is a regular file of at most `limit` bytes. False otherwise.
bool read_whole_file(const std::string& path, size_t limit, std::vector<uint8_t>& out, std::string& why);

// PackFolder::read of one file of exactly `bytes` bytes, the folder opened for it.
bool read_contained_file(const std::string& dir, const std::string& name, uint64_t bytes, std::vector<uint8_t>& out,
                         std::string& why);

// For the probes: the next n reads give NoMemory, as if their buffer couldn't be allocated.
void inject_read_alloc_failures(int n);

}  // namespace radical::render::texture_pack
