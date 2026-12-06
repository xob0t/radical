// The Vita's file system for the loader: sceIo, one positioned read per request.
//
// sceIoPread takes a 64-bit offset and keeps no file position, so reads from several threads
// (the audio streamer and the main thread share .resource files) need no lock and no seek.
// The kernel reads straight into the caller's buffer: no stdio buffer, no extra copy.
//
// Descriptors are pooled (fd_pool.h, pooled_fs.h): a large game's data is more files than the
// Vita lets a process keep open, so the loader's files share a budget of them.
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include "core/log.h"
#include "core/profile.h"
#include "serialize/io.h"
#include "serialize/pooled_fs.h"

namespace radical::serialize {

namespace {

// A process gets about 64 descriptors. The budget is shared with the descriptors other code reports holding (the
// game's own streams through the Win32 shim, the texture pack's container); the rest is left for what nobody counts:
// the log, the system modules the engine loads, stdio files. An open that still fails with EMFILE gives back an idle
// descriptor and tries again (fd_pool.h). RADICAL_IO_FD_CAP overrides the budget.
constexpr size_t kBudget = 56;
constexpr int kNotFound = int(0x80010002);  // SCE_ERROR_ERRNO_ENOENT
constexpr int kTooMany = int(0x80010018);   // SCE_ERROR_ERRNO_EMFILE

PooledFileSystem* make_file_system() {
    const size_t forced = env_count("RADICAL_IO_FD_CAP");
    const size_t limit = env_count("RADICAL_IO_FD_LIMIT");
    DescriptorOps ops;
    ops.open = [](const std::string& path) { return int(sceIoOpen(path.c_str(), SCE_O_RDONLY, 0)); };
    ops.close = [](int fd) { sceIoClose(SceUID(fd)); };
    ops.size = [](int fd) -> int64_t {
        SceIoStat st;
        if (sceIoGetstatByFd(SceUID(fd), &st) < 0 || st.st_size < 0) return -1;
        return int64_t(st.st_size);
    };
    ops.pread = [](int fd, void* dst, size_t len, uint64_t offset) -> int64_t {
        static profile::Counter* const reads = profile::counter("io: read");
        profile::Scope timed(profile::enabled() ? reads : nullptr);
        return sceIoPread(SceUID(fd), dst, SceSize(len), SceOff(offset));
    };
    ops.not_found = kNotFound;
    ops.too_many = kTooMany;
    // RADICAL_PROFILE: how often, and how long, a file is opened (and opened again after its descriptor was closed for
    // another's), on the main thread.
    ops.on_open = [](bool reopen, bool begin) {
        if (!profile::enabled()) return;
        static thread_local profile::Scope* scope = nullptr;
        static profile::Counter* const open = profile::counter("io: open");
        static profile::Counter* const again = profile::counter("io: reopen");
        if (begin) {
            scope = new profile::Scope(reopen ? again : open);
        } else {
            delete scope;
            scope = nullptr;
        }
    };
    auto* fs = new PooledFileSystem(forced ? forced : kBudget, limit, std::move(ops));
    set_pooled_file_system(fs);
    if (forced || limit)
        RLOG("io", "the loader's files share %zu descriptors%s, opens fail past %zu%s", forced ? forced : kBudget,
             forced ? " (RADICAL_IO_FD_CAP)" : "", limit, limit ? " (RADICAL_IO_FD_LIMIT)" : " (no fake limit)");
    return fs;
}

}  // namespace

IFileSystem& default_file_system() {
    static PooledFileSystem* const fs = make_file_system();
    return *fs;
}

int vita_open(const char* path, int flags, int mode, bool held) {
    default_file_system();  // the pool exists, to give a descriptor back
    for (int attempt = 0;; attempt++) {
        const int fd = int(sceIoOpen(path, flags, SceMode(mode)));
        if (fd != kTooMany || attempt >= 16 || !shed_descriptor()) {
            if (fd == kTooMany) RERROR("io", "sceIoOpen %s: out of descriptors, and the loader has none idle", path);
            if (fd >= 0 && held) external_descriptor_opened();
            return fd;
        }
    }
}

int vita_close(int fd, bool held) {
    const int rc = sceIoClose(SceUID(fd));
    if (held && rc >= 0) external_descriptor_closed();
    return rc;
}

}  // namespace radical::serialize

// For code outside the engine's libraries (dn2cpp's Win32 shim), which may link without the loader.
extern "C" int radical_io_open(const char* path, int flags, int mode, int held) {
    return radical::serialize::vita_open(path, flags, mode, held != 0);
}
extern "C" int radical_io_close(int fd, int held) { return radical::serialize::vita_close(fd, held != 0); }
