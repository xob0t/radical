#include "serialize/io.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "core/log.h"
#include "serialize/pooled_fs.h"
#include "core/mutex.h"

namespace radical::serialize {

namespace {

class StdFile : public IFile {
public:
    StdFile(std::FILE* f, uint64_t size, std::string path) : f_(f), size_(size), path_(std::move(path)) {}
    ~StdFile() override { std::fclose(f_); }
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        if (len == 0) return true;
        // Untimed unless a read observer is set (a first-use trace): one relaxed load on every read.
        if (!read_observed()) return seek(offset) && std::fread(dst, 1, len, f_) == len;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = seek(offset) && std::fread(dst, 1, len, f_) == len;
        const uint64_t ns = uint64_t(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        add_this_thread_io_ns(ns);
        notify_read(path_, offset, len, ns);
        return ok;
    }

    static bool seek_file(std::FILE* f, uint64_t offset, int whence) {
#if defined(_WIN32)
        return _fseeki64(f, static_cast<long long>(offset), whence) == 0;
#else
        return fseeko(f, static_cast<off_t>(offset), whence) == 0;
#endif
    }
    static int64_t tell_file(std::FILE* f) {
#if defined(_WIN32)
        return _ftelli64(f);
#else
        return static_cast<int64_t>(ftello(f));
#endif
    }

private:
    bool seek(uint64_t offset) { return seek_file(f_, offset, SEEK_SET); }
    std::FILE* f_;
    uint64_t size_;
    std::string path_;
};

}  // namespace

std::unique_ptr<IFile> StdFileSystem::open(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return nullptr;
    if (!StdFile::seek_file(f, 0, SEEK_END)) { std::fclose(f); return nullptr; }
    int64_t size = StdFile::tell_file(f);
    if (size < 0) { std::fclose(f); return nullptr; }
    return std::unique_ptr<IFile>(new StdFile(f, static_cast<uint64_t>(size), path));
}

#ifndef __vita__
namespace {

// stdio files behind small-integer descriptors, for the pool (RADICAL_IO_FD_CAP): the loader's reads take the path
// they take on the Vita, so a game's reopens can be counted on PC.
class StdioDescriptors {
public:
    static constexpr int kNotFound = -ENOENT;
    static constexpr int kTooMany = -EMFILE;

    int open(const std::string& path) {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return errno == EMFILE || errno == ENFILE ? kTooMany : kNotFound;
        std::lock_guard<platform::Mutex> lk(m_);
        for (size_t i = 0; i < files_.size(); i++)
            if (!files_[i]->f) {
                files_[i]->f = f;
                return int(i);
            }
        files_.push_back(std::make_unique<Entry>());
        files_.back()->f = f;
        return int(files_.size() - 1);
    }
    void close(int fd) {
        Entry* e = entry(fd);
        std::lock_guard<platform::Mutex> lk(e->io);
        std::fclose(e->f);
        std::lock_guard<platform::Mutex> lk2(m_);
        e->f = nullptr;
    }
    int64_t size(int fd) {
        Entry* e = entry(fd);
        std::lock_guard<platform::Mutex> lk(e->io);
        if (!StdFile::seek_file(e->f, 0, SEEK_END)) return -1;
        return StdFile::tell_file(e->f);
    }
    int64_t pread(int fd, void* dst, size_t len, uint64_t offset) {
        Entry* e = entry(fd);
        std::lock_guard<platform::Mutex> lk(e->io);
        if (!StdFile::seek_file(e->f, offset, SEEK_SET)) return -1;
        size_t n = std::fread(dst, 1, len, e->f);
        return n ? int64_t(n) : -1;
    }

private:
    struct Entry {
        std::FILE* f = nullptr;
        platform::Mutex io;  // a seek and its read
    };
    Entry* entry(int fd) {
        std::lock_guard<platform::Mutex> lk(m_);
        return files_[size_t(fd)].get();
    }
    platform::Mutex m_;
    std::vector<std::unique_ptr<Entry>> files_;  // stable addresses
};

IFileSystem* make_default_file_system() {
    const size_t cap = env_count("RADICAL_IO_FD_CAP");
    if (!cap) return new StdFileSystem;
    static StdioDescriptors d;
    DescriptorOps ops;
    ops.open = [](const std::string& p) { return d.open(p); };
    ops.close = [](int fd) { d.close(fd); };
    ops.size = [](int fd) { return d.size(fd); };
    ops.pread = [](int fd, void* dst, size_t len, uint64_t off) { return d.pread(fd, dst, len, off); };
    ops.not_found = StdioDescriptors::kNotFound;
    ops.too_many = StdioDescriptors::kTooMany;
    const size_t limit = env_count("RADICAL_IO_FD_LIMIT");
    auto* fs = new PooledFileSystem(cap, limit, std::move(ops));
    set_pooled_file_system(fs);
    if (limit) RLOG("io", "the loader's files share %zu descriptors (RADICAL_IO_FD_CAP), opens fail past %zu "
                    "(RADICAL_IO_FD_LIMIT)", cap, limit);
    else RLOG("io", "the loader's files share %zu descriptors (RADICAL_IO_FD_CAP)", cap);
    return fs;
}

}  // namespace

IFileSystem& default_file_system() {
    static IFileSystem* const fs = make_default_file_system();
    return *fs;
}
#endif

bool MemoryFile::read(uint64_t offset, void* dst, size_t len) {
    if (offset > data_.size() || len > data_.size() - offset) return false;
    if (len) std::memcpy(dst, data_.data() + offset, len);
    return true;
}

bool ByteReader::raw(void* dst, size_t n) {
    if (failed_ || n > remaining()) {
        failed_ = true;
        if (n) std::memset(dst, 0, n);
        pos_ = size_;
        return false;
    }
    if (n == 0) return true;
    if (!stream_) {
        std::memcpy(dst, data_ + pos_, n);
        pos_ += n;
        return true;
    }
    uint8_t* out = static_cast<uint8_t*>(dst);
    size_t need = n;
    while (need > 0) {
        if (pos_ >= stream_->buf_start && pos_ < stream_->buf_start + stream_->buf_len) {
            const size_t avail = (stream_->buf_start + stream_->buf_len) - pos_;
            const size_t take = avail < need ? avail : need;
            std::memcpy(out, stream_->buf + (pos_ - stream_->buf_start), take);
            out += take;
            pos_ += take;
            need -= take;
            continue;
        }
        if (stream_->buf_cap == 0 || need >= stream_->buf_cap) {
            if (!stream_->read || !stream_->read(stream_->ctx, pos_, out, need)) {
                failed_ = true;
                std::memset(dst, 0, n);
                pos_ = size_;
                return false;
            }
            pos_ += need;
            return true;
        }
        size_t want = size_ - pos_;
        if (want > stream_->buf_cap) want = stream_->buf_cap;
        if (!stream_->read || !stream_->read(stream_->ctx, pos_, stream_->buf, want)) {
            failed_ = true;
            std::memset(dst, 0, n);
            pos_ = size_;
            return false;
        }
        stream_->buf_start = pos_;
        stream_->buf_len = want;
    }
    return true;
}

uint64_t ByteReader::num(int n) {
    uint8_t b[8] = {};
    if (!raw(b, static_cast<size_t>(n))) return 0;
    uint64_t v = 0;
    if (big_) {
        for (int i = 0; i < n; ++i) v = (v << 8) | b[i];
    } else {
        for (int i = n - 1; i >= 0; --i) v = (v << 8) | b[i];
    }
    return v;
}

float ByteReader::f32() {
    uint32_t u = u32();
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

double ByteReader::f64() {
    uint64_t u = u64();
    double d;
    std::memcpy(&d, &u, 8);
    return d;
}

bool ByteReader::cstr(std::string& out) {
    out.clear();
    if (failed_) return false;
    if (!stream_) {
        const void* nul = std::memchr(data_ + pos_, 0, remaining());
        if (!nul) { failed_ = true; pos_ = size_; return false; }
        size_t len = static_cast<const uint8_t*>(nul) - (data_ + pos_);
        out.assign(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len + 1;
        return true;
    }
    for (;;) {
        uint8_t c = 0;
        if (!raw(&c, 1)) { out.clear(); return false; }
        if (c == 0) return true;
        out.push_back(static_cast<char>(c));
    }
}

bool ByteReader::aligned_string_view(const char*& data, uint32_t& len) {
    data = nullptr;
    len = 0;
    if (stream_) {
        failed_ = true;
        return false;
    }
    int32_t n = i32();
    if (!ok()) return false;
    if (n < 0 || static_cast<size_t>(n) > remaining()) {
        failed_ = true;
        return false;
    }
    data = reinterpret_cast<const char*>(data_ + pos_);
    len = static_cast<uint32_t>(n);
    pos_ += static_cast<size_t>(n);
    align(4);
    return ok();
}

bool ByteReader::aligned_string(std::string& out) {
    out.clear();
    if (!stream_) {
        const char* data = nullptr;
        uint32_t len = 0;
        if (!aligned_string_view(data, len)) return false;
        out.assign(data, len);
        return true;
    }
    int32_t n = i32();
    if (!ok()) return false;
    if (n < 0 || static_cast<size_t>(n) > remaining()) {
        failed_ = true;
        return false;
    }
    out.resize(static_cast<size_t>(n));
    if (n > 0 && !raw(&out[0], static_cast<size_t>(n))) {
        out.clear();
        return false;
    }
    align(4);
    return ok();
}

std::string join_path(const std::string& dir, const std::string& rel) {
    if (dir.empty()) return rel;
    char last = dir.back();
    if (last == '/' || last == '\\') return dir + rel;
    return dir + "/" + rel;
}

std::string base_name(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? path : path.substr(p + 1);
}

std::string to_lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

}  // namespace radical::serialize
