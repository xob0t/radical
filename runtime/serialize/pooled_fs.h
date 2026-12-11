// A file system whose files share a few descriptors (fd_pool.h): the Vita's (io_vita.cpp), and the PC's under
// RADICAL_IO_FD_CAP, which runs a game's loads through the same pool to see its reopens without a console.
//
// Debug knobs, read once when the file system is made:
// - RADICAL_IO_FD_CAP=N: the pool's budget (the Vita's default is in io_vita.cpp; on PC it turns the pool on).
// - RADICAL_IO_FD_LIMIT=N: a fake process limit. An open fails with the platform's EMFILE once N descriptors are open
//   (the pool's and those reported through external_descriptor_opened), as a console does past its limit. With a
//   cap above the limit, it shows the pool recovering from EMFILE.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "serialize/fd_pool.h"
#include "serialize/io.h"

namespace radical::serialize {

struct DescriptorOps {
    std::function<int(const std::string&)> open;  // a read-only descriptor (>= 0), or a negative error
    std::function<void(int)> close;
    std::function<int64_t(int)> size;  // < 0 on an error
    // Reads up to len bytes at offset: the count read, <= 0 on an error. Several threads may read one descriptor.
    std::function<int64_t(int, void*, size_t, uint64_t)> pread;
    int not_found = 0;  // open's error for a file that isn't there
    int too_many = 0;   // open's error for no descriptor left (EMFILE)
    // Called around every open (the Vita times them under RADICAL_PROFILE); optional.
    std::function<void(bool reopen, bool begin)> on_open;
};

// Reads through a pooled file system, on every thread.
struct ReadCounts {
    std::atomic<uint64_t> reads{0}, bytes{0}, ns{0};
};

class PooledFileSystem : public IFileSystem {
public:
    // limit: a fake process limit (0: none), see RADICAL_IO_FD_LIMIT.
    PooledFileSystem(size_t cap, size_t limit, DescriptorOps ops);
    std::unique_ptr<IFile> open(const std::string& path) override;

    FdPool& pool() { return pool_; }
    // The pool's counters, its open time and the files reopened most, in one log line (and the files on a second).
    void log_stats(const char* when);

    // A descriptor outside the pool, counted against its budget (and the fake limit).
    void external_opened();
    void external_closed();

private:
    int open_descriptor(const std::string& path, bool reopen);

    DescriptorOps ops_;
    const size_t limit_;
    std::atomic<size_t> live_{0};      // descriptors open, the pool's and external ones (for the fake limit)
    std::atomic<uint64_t> open_ns_{0};  // time in opens, first opens and reopens, on every thread
    std::atomic<uint64_t> reopen_ns_{0};
    std::atomic<uint64_t> fake_emfile_{0};
    ReadCounts reads_;
    FdPool pool_;
};

// The process's pooled file system, once default_file_system() made one (the Vita's always, the PC's under
// RADICAL_IO_FD_CAP); null otherwise.
PooledFileSystem* pooled_file_system();
void set_pooled_file_system(PooledFileSystem* fs);
// The pool's counters in the log, if there is one (start-up's frames and the end of a run call it).
void log_descriptor_stats(const char* when);

// For descriptors held outside the pool, on any platform (no-ops without a pool): opened() takes one out of the
// pool's budget, closed() gives it back; shed() closes one of the pool's idle descriptors after another open's
// EMFILE, and says whether it could.
void external_descriptor_opened();
void external_descriptor_closed();
bool shed_descriptor();

// Time this thread spent in the loader's reads (pooled files) and in reads others add (add_this_thread_io_ns: the
// texture substitution pack's), in ns, since the thread started: first-use traces take differences of it.
uint64_t this_thread_io_ns();
void add_this_thread_io_ns(uint64_t ns);

// Called after every read of the loader's files (StdFileSystem's and the pool's) on the thread that read: the file's
// path, the offset, the bytes and the time it took. One observer (null: none); first-use traces log the main thread's
// reads that no traced load accounts for.
using ReadObserver = void (*)(const std::string& path, uint64_t offset, size_t len, uint64_t ns);
void set_read_observer(ReadObserver observer);
// Whether an observer is set: one relaxed load, the only cost a read pays for it when none is (the usual case). A
// StdFileSystem read is timed only then.
extern std::atomic<bool> g_read_observed;
inline bool read_observed() { return g_read_observed.load(std::memory_order_relaxed); }
void notify_read(const std::string& path, uint64_t offset, size_t len, uint64_t ns);

// The size_t value of an environment variable, or 0.
size_t env_count(const char* name);

}  // namespace radical::serialize
