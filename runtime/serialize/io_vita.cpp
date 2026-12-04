// The Vita's file system for the loader: sceIo, one positioned read per request.
//
// sceIoPread takes a 64-bit offset and keeps no file position, so reads from several threads
// (the audio streamer and the main thread share .resource files) need no lock and no seek.
// The kernel reads straight into the caller's buffer: no stdio buffer, no extra copy.
//
// Descriptors are pooled (fd_pool.h): a large game's data is more files than the Vita lets a
// process keep open, so at most kMaxOpen of them are open at once.
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include "core/log.h"
#include "core/profile.h"
#include "serialize/fd_pool.h"
#include "serialize/io.h"

namespace radical::serialize {

namespace {

// Half of what a process gets: the game's own files (saves, its FMOD banks through FileStream), the log, the
// texture pack's container, the run's files and the system modules the engine loads open theirs outside the pool.
constexpr size_t kMaxOpen = 32;
constexpr int kNotFound = int(0x80010002);  // SCE_ERROR_ERRNO_ENOENT

FdPool& pool() {
    static FdPool p(
        kMaxOpen,
        [](const std::string& path) {
            // RADICAL_PROFILE: how often, and how long, a file closed for another's descriptor is opened again.
            static profile::Counter* const reopen = profile::counter("io: reopen");
            profile::Scope timed(profile::enabled() ? reopen : nullptr);
            return int(sceIoOpen(path.c_str(), SCE_O_RDONLY, 0));
        },
        [](int fd) { sceIoClose(SceUID(fd)); });
    return p;
}

class SceIoFile : public IFile {
public:
    SceIoFile(FdPool::Slot* slot, uint64_t size) : slot_(slot), size_(size) {}
    ~SceIoFile() override { pool().remove(slot_); }
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        int fd = pool().acquire(slot_);
        if (fd < 0) {
            RERROR("io", "%s: reopening it failed: 0x%08x (%zu descriptors of the loader's %zu open)",
                   slot_->path.c_str(), unsigned(fd), pool().open_count(), pool().cap());
            return false;
        }
        static profile::Counter* const reads = profile::counter("io: read");
        profile::Scope timed(profile::enabled() ? reads : nullptr);
        bool ok = true;
        auto* p = static_cast<uint8_t*>(dst);
        while (len) {
            // The kernel takes at most 2 GiB - 1 per call; reads are split well below that.
            SceSize chunk = SceSize(len > (64u << 20) ? (64u << 20) : len);
            int n = sceIoPread(SceUID(fd), p, chunk, SceOff(offset));
            if (n <= 0) {
                RERROR("io", "sceIoPread of %u bytes at %llu failed: 0x%08x", unsigned(chunk),
                       (unsigned long long)offset, unsigned(n));
                ok = false;
                break;
            }
            p += n;
            offset += uint64_t(n);
            len -= size_t(n);
        }
        pool().release(slot_);
        return ok;
    }

private:
    FdPool::Slot* slot_;
    uint64_t size_;
};

class SceIoFileSystem : public IFileSystem {
public:
    std::unique_ptr<IFile> open(const std::string& path) override {
        SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
        if (fd < 0) {
            // A file that isn't there is an answer; any other failure (out of descriptors) must not look like one.
            if (int(fd) != kNotFound)
                RERROR("io", "sceIoOpen %s failed: 0x%08x (%zu descriptors of the loader's %zu open)", path.c_str(),
                       unsigned(fd), pool().open_count(), pool().cap());
            return nullptr;
        }
        SceIoStat st;
        if (sceIoGetstatByFd(fd, &st) < 0 || st.st_size < 0) {
            sceIoClose(fd);
            return nullptr;
        }
        return std::unique_ptr<IFile>(new SceIoFile(pool().add(path, int(fd)), uint64_t(st.st_size)));
    }
};

}  // namespace

IFileSystem& default_file_system() {
    static SceIoFileSystem fs;
    return fs;
}

}  // namespace radical::serialize
