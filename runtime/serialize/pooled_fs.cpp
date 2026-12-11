#include "serialize/pooled_fs.h"

#include <chrono>
#include <cstdlib>
#include <string>

#include "core/log.h"
#include "serialize/block_cache.h"

namespace radical::serialize {

namespace {

std::atomic<PooledFileSystem*> g_pooled{nullptr};
std::atomic<ReadObserver> g_read_observer{nullptr};
}  // namespace

std::atomic<bool> g_read_observed{false};

namespace {
thread_local uint64_t t_io_ns = 0;

uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

class PooledFile : public IFile {
public:
    PooledFile(FdPool& pool, const DescriptorOps& ops, ReadCounts& counts, FdPool::Slot* slot, uint64_t size)
        : pool_(pool), ops_(ops), counts_(counts), slot_(slot), size_(size) {}
    ~PooledFile() override { pool_.remove(slot_); }
    uint64_t size() const override { return size_; }
    // Positional reads (DescriptorOps::pread): several threads may read one descriptor.
    bool concurrent_reads() const override { return true; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        if (len == 0) return true;
        int fd = pool_.acquire(slot_);
        if (fd < 0) {
            RERROR("io", "%s: reopening it failed: 0x%08x (%zu descriptors of the loader's %zu open)",
                   slot_->path.c_str(), unsigned(fd), pool_.open_count(), pool_.cap());
            return false;
        }
        counts_.reads++;
        counts_.bytes += len;
        const uint64_t offset0 = offset, len0 = len;
        const uint64_t t0 = now_ns();
        bool ok = true;
        auto* p = static_cast<uint8_t*>(dst);
        while (len) {
            // The Vita's kernel takes at most 2 GiB - 1 per call; reads are split well below that.
            size_t chunk = len > (64u << 20) ? (64u << 20) : len;
            int64_t n = ops_.pread(fd, p, chunk, offset);
            if (n <= 0) {
                RERROR("io", "%s: reading %zu bytes at %llu failed: 0x%08x", slot_->path.c_str(), chunk,
                       (unsigned long long)offset, unsigned(n));
                ok = false;
                break;
            }
            p += n;
            offset += uint64_t(n);
            len -= size_t(n);
        }
        pool_.release(slot_);
        const uint64_t spent = now_ns() - t0;
        counts_.ns += spent;
        t_io_ns += spent;
        if (read_observed()) notify_read(slot_->path, offset0, size_t(len0), spent);
        return ok;
    }

private:
    FdPool& pool_;
    const DescriptorOps& ops_;
    ReadCounts& counts_;
    FdPool::Slot* slot_;
    uint64_t size_;
};

}  // namespace

uint64_t this_thread_io_ns() { return t_io_ns; }
void add_this_thread_io_ns(uint64_t ns) { t_io_ns += ns; }

void set_read_observer(ReadObserver observer) {
    g_read_observer.store(observer);
    g_read_observed.store(observer != nullptr, std::memory_order_relaxed);
}
void notify_read(const std::string& path, uint64_t offset, size_t len, uint64_t ns) {
    if (ReadObserver o = g_read_observer.load(std::memory_order_relaxed)) o(path, offset, len, ns);
}

PooledFileSystem::PooledFileSystem(size_t cap, size_t limit, DescriptorOps ops)
    : ops_(std::move(ops)),
      limit_(limit),
      pool_(
          cap, [this](const std::string& path, bool reopen) { return open_descriptor(path, reopen); },
          [this](int fd) {
              ops_.close(fd);
              live_--;
          },
          ops_.too_many) {}

int PooledFileSystem::open_descriptor(const std::string& path, bool reopen) {
    if (limit_ && live_.load() >= limit_) {
        fake_emfile_++;
        return ops_.too_many;
    }
    if (ops_.on_open) ops_.on_open(reopen, true);
    const uint64_t t0 = now_ns();
    int fd = ops_.open(path);
    const uint64_t dt = now_ns() - t0;
    if (ops_.on_open) ops_.on_open(reopen, false);
    open_ns_ += dt;
    if (reopen) reopen_ns_ += dt;
    if (fd >= 0) live_++;
    return fd;
}

std::unique_ptr<IFile> PooledFileSystem::open(const std::string& path) {
    FdPool::Slot* slot = pool_.add(path);
    int fd = pool_.acquire(slot);
    if (fd < 0) {
        // A file that isn't there is an answer; any other failure (out of descriptors) must not look like one.
        if (fd != ops_.not_found) {
            const FdPool::Stats st = pool_.stats();
            RERROR("io", "opening %s failed: 0x%08x (%zu descriptors of the loader's %zu open, %zu held elsewhere)",
                   path.c_str(), unsigned(fd), st.open, pool_.cap(), st.external);
        }
        pool_.remove(slot);
        return nullptr;
    }
    const int64_t size = ops_.size(fd);
    pool_.release(slot);
    if (size < 0) {
        pool_.remove(slot);
        return nullptr;
    }
    return std::unique_ptr<IFile>(new PooledFile(pool_, ops_, reads_, slot, uint64_t(size)));
}

void PooledFileSystem::external_opened() {
    live_++;
    pool_.external_opened();
}

void PooledFileSystem::external_closed() {
    live_--;
    pool_.external_closed();
}

void PooledFileSystem::log_stats(const char* when) {
    const FdPool::Stats st = pool_.stats();
    RLOG("io", "descriptors at %s: %zu open of the loader's %zu (peak %zu), %zu held elsewhere; %llu files opened, "
         "%llu reopens, %llu evictions, %llu EMFILE retries%s, %llu waits; opens took %.1f ms, reopens %.1f ms%s; "
         "%llu reads, %.1f MiB, %.1f ms",
         when, st.open, pool_.cap(), st.peak, st.external, (unsigned long long)st.opens,
         (unsigned long long)st.reopens, (unsigned long long)st.evictions, (unsigned long long)st.emfile,
         fake_emfile_ ? (" (" + std::to_string(fake_emfile_.load()) + " of them the fake limit's)").c_str() : "",
         (unsigned long long)st.waits, double(open_ns_.load()) / 1e6, double(reopen_ns_.load()) / 1e6,
         st.ceiling ? (", kept to " + std::to_string(st.ceiling) + " since the last EMFILE").c_str() : "",
         (unsigned long long)reads_.reads.load(), double(reads_.bytes.load()) / 1048576.0, double(reads_.ns.load()) / 1e6);
    const BlockCache::Stats bc = BlockCache::shared().stats();
    RLOG("io",
         "serialized-file block cache at %s: %llu blocks found, %llu runs read (%.1f MiB), %zu of %zu blocks held, "
         "%llu frame boosts",
         when, (unsigned long long)bc.hits, (unsigned long long)bc.misses, double(bc.bytes) / 1048576.0, bc.blocks,
         bc.capacity, (unsigned long long)bc.frame_boosts);
    if (!st.reopens) return;
    std::string top;
    for (const auto& f : pool_.opens_by_file(8)) {
        if (!top.empty()) top += ", ";
        top += base_name(f.first) + " " + std::to_string(f.second);
    }
    RLOG("io", "opened most at %s: %s", when, top.c_str());
}

PooledFileSystem* pooled_file_system() { return g_pooled.load(); }
void set_pooled_file_system(PooledFileSystem* fs) { g_pooled.store(fs); }

void log_descriptor_stats(const char* when) {
    if (PooledFileSystem* fs = g_pooled.load()) {
        fs->log_stats(when);
        return;
    }
    const BlockCache::Stats bc = BlockCache::shared().stats();
    if (bc.hits || bc.misses) {
        RLOG("io",
             "serialized-file block cache at %s: %llu blocks found, %llu runs read (%.1f MiB), %zu of %zu blocks held, "
             "%llu frame boosts",
             when, (unsigned long long)bc.hits, (unsigned long long)bc.misses, double(bc.bytes) / 1048576.0, bc.blocks,
             bc.capacity, (unsigned long long)bc.frame_boosts);
    }
}

void external_descriptor_opened() {
    if (PooledFileSystem* fs = g_pooled.load()) fs->external_opened();
}
void external_descriptor_closed() {
    if (PooledFileSystem* fs = g_pooled.load()) fs->external_closed();
}
bool shed_descriptor() {
    PooledFileSystem* fs = g_pooled.load();
    return fs && fs->pool().shed();
}

size_t env_count(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return 0;
    char* end = nullptr;
    unsigned long long n = std::strtoull(v, &end, 10);
    return end && *end == '\0' ? size_t(n) : 0;
}

}  // namespace radical::serialize
