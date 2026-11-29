// The Vita's file system for the loader: sceIo, one positioned read per request.
//
// sceIoPread takes a 64-bit offset and keeps no file position, so reads from several threads
// (the audio streamer and the main thread share .resource files) need no lock and no seek.
// The kernel reads straight into the caller's buffer: no stdio buffer, no extra copy.
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include "core/log.h"
#include "serialize/io.h"

namespace radical::serialize {

namespace {

class SceIoFile : public IFile {
public:
    SceIoFile(SceUID fd, uint64_t size) : fd_(fd), size_(size) {}
    ~SceIoFile() override { sceIoClose(fd_); }
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        auto* p = static_cast<uint8_t*>(dst);
        while (len) {
            // The kernel takes at most 2 GiB - 1 per call; reads are split well below that.
            SceSize chunk = SceSize(len > (64u << 20) ? (64u << 20) : len);
            int n = sceIoPread(fd_, p, chunk, SceOff(offset));
            if (n <= 0) {
                RERROR("io", "sceIoPread of %u bytes at %llu failed: 0x%08x", unsigned(chunk),
                       (unsigned long long)offset, unsigned(n));
                return false;
            }
            p += n;
            offset += uint64_t(n);
            len -= size_t(n);
        }
        return true;
    }

private:
    SceUID fd_;
    uint64_t size_;
};

class SceIoFileSystem : public IFileSystem {
public:
    std::unique_ptr<IFile> open(const std::string& path) override {
        SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
        if (fd < 0) return nullptr;
        SceIoStat st;
        if (sceIoGetstatByFd(fd, &st) < 0 || st.st_size < 0) {
            sceIoClose(fd);
            return nullptr;
        }
        return std::unique_ptr<IFile>(new SceIoFile(fd, uint64_t(st.st_size)));
    }
};

}  // namespace

IFileSystem& default_file_system() {
    static SceIoFileSystem fs;
    return fs;
}

}  // namespace radical::serialize
