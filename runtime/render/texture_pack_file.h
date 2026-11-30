// Reading a texture pack's files (render/texture_pack.h): the manifest, and pages by the plain names
// the manifest gives them, in the folder the manifest was opened in, or (manifest format 7) at their
// offsets in the pack's containers, which are opened once. Pure file access, no engine state, so it
// is unit-tested on its own (tests/core/texture_pack_manifest_test.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace radical::render::texture_pack {

enum class ReadResult {
    Ok,
    Invalid,   // missing, not a regular file right in the folder, the wrong size, a failed read
    NoMemory,  // the buffer for its bytes couldn't be allocated: try again later
};

// What a read does around each call it makes to the device. Reads go to the device in pieces of at
// most kReadChunk bytes; each piece, and the open, type and size check and close of a page's own
// file, is one call. The read calls enter() before it, which may block, and leave() once it returns,
// always as a pair: the loader's worker waits in enter() while the main thread reads, and the main
// thread, when it starts reading, waits for the one call the worker is between enter() and leave()
// in, so a page a draw needs now doesn't queue behind read-ahead on a slow card
// (texture_pack_preload.h).
class ReadGate {
public:
    virtual ~ReadGate() = default;
    virtual void enter() const = 0;
    virtual void leave() const = 0;
};
constexpr size_t kReadChunk = size_t(128) << 10;

// A read's time, the same for a page's own file and a page in a container:
//   open   opening a page's own file, checking its type and size and closing it (0 in a container,
//          which is open already);
//   read   the positional reads of its bytes, and nothing else;
//   gated  apart from both, the time the gate held its calls back.
// The buffer's allocation is in none of them.
struct ReadTimes {
    double open = 0, read = 0, gated = 0;
};

// A pack's folder, opened once when the pack is opened, and the files in it read through that.
//   - Windows: a handle to the folder, opened without FILE_SHARE_DELETE so the folder can't be
//     renamed or removed while it is open, and each file opened relative to that handle
//     (NtCreateFile with RootDirectory). The path isn't looked up again, so a page can't come from
//     another folder that later took the path.
//   - POSIX: a descriptor of the folder, and openat(O_NOFOLLOW) relative to it.
//   - The Vita has no relative opens and no links: files are opened by the folder's path.
// Every file is opened without following a reparse point or link, and its type and size are checked
// on the open handle (or descriptor) its bytes are then read from, before anything is read.
//
// Containers (manifest format 7) are files of the folder opened once, by open_container, with the
// same checks, and held open until close(): every read of a page in one is a positional read on that
// handle (Windows: ReadFile at an offset, opened without FILE_SHARE_WRITE or FILE_SHARE_DELETE, so
// nothing can change or replace it while the pack is open; POSIX pread; the Vita sceIoPread). The
// main thread and the loader's worker may read one container at once.
class PackFolder {
public:
    PackFolder();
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
    ReadResult read(const std::string& name, uint64_t bytes, bool exact, std::vector<uint8_t>& out, std::string& why,
                    const ReadGate* gate = nullptr, ReadTimes* times = nullptr) const;

    // Opens the container `name` (a plain file name) for good: it must be a regular file right in the
    // folder of exactly `size` bytes, checked on the handle its pages are then read from. Its index
    // for read_at, or -1 with the reason. Called before any read_at (the containers' list isn't
    // guarded: it is made while only the opening thread uses the folder).
    int open_container(const std::string& name, uint64_t size, std::string& why);
    size_t containers() const;
    // Reads `bytes` bytes at `offset` in container `c` into `out` (resized to them). The range must lie
    // in the container's size as opened. Invalid for a range past it or a read that fails or ends short.
    ReadResult read_at(int c, uint64_t offset, uint64_t bytes, std::vector<uint8_t>& out, std::string& why,
                       const ReadGate* gate = nullptr, ReadTimes* times = nullptr) const;

private:
    struct Container;
    std::string path_;
    std::vector<std::unique_ptr<Container>> containers_;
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
