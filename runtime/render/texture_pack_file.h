// Reads the manifest through its folder and pages at their offsets in open containers.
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
// most kReadChunk bytes. The read calls enter() before each piece, which may block, and leave()
// once it returns. the loader's worker waits in enter() while the main thread reads, and the main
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

// Time spent in positional reads and waiting at the gate.
struct ReadTimes {
    double read = 0, gated = 0;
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
// Containers are files of the folder opened once, by open_container, with the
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

    // Reads a manifest of at most `limit` bytes. Its name must be a plain file name.
    // The open checks reject reparse points, folders and devices.
    ReadResult read_manifest(const std::string& name, size_t limit, std::vector<uint8_t>& out, std::string& why) const;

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
    // Reads `bytes` bytes at `offset` in container `c` directly into `dst[0..bytes)` without allocating.
    // The range must lie in the container's size as opened, and `dst` must be non-null when `bytes > 0`.
    ReadResult read_into(int c, uint64_t offset, uint64_t bytes, uint8_t* dst, std::string& why,
                         const ReadGate* gate = nullptr, ReadTimes* times = nullptr) const;

private:
    struct Container;
    std::string path_;
    std::vector<std::unique_ptr<Container>> containers_;
#ifdef _WIN32
    void* handle_ = nullptr;
#elif !defined(__vita__) && !defined(__SWITCH__)
    int fd_ = -1;
#else
    bool open_ = false;
#endif
};

// Reads `path` (UTF-8) whole, if it is a regular file of at most `limit` bytes. False otherwise.
bool read_whole_file(const std::string& path, size_t limit, std::vector<uint8_t>& out, std::string& why);

// For the probes: the next n reads give NoMemory, as if their buffer couldn't be allocated.
void inject_read_alloc_failures(int n);

}  // namespace radical::render::texture_pack
