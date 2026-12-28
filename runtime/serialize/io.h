// File access and byte decoding for the serialized-file loader.
//
// Everything in runtime/serialize reads files through IFileSystem/IFile, so a host can map them
// to stdio, sceIo or a bundle without the loader knowing. Offsets are 64-bit even on 32-bit
// targets (format 22 files and .resource streams can pass 4 GB).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace radical::serialize {

class IFile {
public:
    virtual ~IFile() = default;
    virtual uint64_t size() const = 0;
    // Reads exactly len bytes at offset. False on a short read or an I/O error.
    virtual bool read(uint64_t offset, void* dst, size_t len) = 0;
    // Whether read() may run on two threads at once (positional reads). A file that can't (a stdio stream: a seek,
    // then a read) is read by one thread at a time, under its owner's lock.
    virtual bool concurrent_reads() const { return false; }
    // Whether this file already maintains its own block cache (e.g. a UnityFS Bundle entry), so
    // SerializedFile::read_range() should read directly instead of double-caching in BlockCache.
    virtual bool self_cached() const { return false; }
};

class IFileSystem {
public:
    virtual ~IFileSystem() = default;
    // Opens a file for reading; nullptr if it doesn't exist. Paths use '/'.
    virtual std::unique_ptr<IFile> open(const std::string& path) = 0;
};

// stdio-backed file system, the default on PC. Paths are passed to fopen as UTF-8.
class StdFileSystem : public IFileSystem {
public:
    std::unique_ptr<IFile> open(const std::string& path) override;
};

// The platform's own file system, for the engine's reads of the game's data: StdFileSystem on
// PC, sceIo on the Vita (io_vita.cpp: positioned reads with 64-bit offsets, no stdio buffer).
IFileSystem& default_file_system();

#ifdef __vita__
// sceIoOpen for a file outside the loader (io_vita.cpp). A process has few descriptors and the loader's pool keeps
// some: on EMFILE this gives one of the pool's idle ones back and tries again. With `held`, the descriptor stays open
// a while (a stream, a container) and comes out of the pool's budget until vita_close(fd, true).
int vita_open(const char* path, int flags, int mode, bool held);
int vita_close(int fd, bool held);
#endif

// A file held in memory (tests, decompressed bundle members).
class MemoryFile : public IFile {
public:
    explicit MemoryFile(std::vector<uint8_t> data) : data_(std::move(data)) {}
    uint64_t size() const override { return data_.size(); }
    bool read(uint64_t offset, void* dst, size_t len) override;
    bool concurrent_reads() const override { return true; }
    const std::vector<uint8_t>& data() const { return data_; }

private:
    std::vector<uint8_t> data_;
};

// Reads little- or big-endian values from a byte range. Never throws: a read past the end sets
// the error flag and returns zeros, so callers check ok() once after a batch of reads.
// Alignment is relative to the start of the range.
class ByteReader {
public:
    // Buffered streaming source for reading a large serialized object's fields without buffering
    // the entire object into one contiguous vector. `buf` is a caller-owned scratch window.
    struct Stream {
        bool (*read)(void* ctx, uint64_t offset, void* dst, size_t len) = nullptr;
        void* ctx = nullptr;
        uint8_t* buf = nullptr;
        size_t buf_cap = 0;
        size_t buf_start = 0;
        size_t buf_len = 0;
    };

    ByteReader() = default;
    ByteReader(const uint8_t* data, size_t size, bool big_endian = false)
        : data_(data), size_(size), big_(big_endian) {}
    ByteReader(Stream* stream, size_t size, bool big_endian = false)
        : size_(size), big_(big_endian), stream_(stream) {}

    bool ok() const { return !failed_; }
    void fail() { failed_ = true; }
    bool is_stream() const { return stream_ != nullptr; }
    size_t pos() const { return pos_; }
    size_t size() const { return size_; }
    size_t remaining() const { return pos_ <= size_ ? size_ - pos_ : 0; }
    const uint8_t* data() const { return data_; }
    const uint8_t* cursor() const { return data_ + pos_; }
    bool big_endian() const { return big_; }

    void seek(size_t pos) {
        if (pos > size_) failed_ = true;
        else pos_ = pos;
    }
    bool skip(size_t n) {
        if (n > remaining()) { failed_ = true; pos_ = size_; return false; }
        pos_ += n;
        return true;
    }
    void align(size_t a = 4) {
        size_t pad = (a - pos_ % a) % a;
        if (pad > remaining()) { failed_ = true; pos_ = size_; return; }
        pos_ += pad;
    }

    uint8_t u8() { uint8_t v = 0; raw(&v, 1); return v; }
    int8_t i8() { return static_cast<int8_t>(u8()); }
    bool boolean() { return u8() != 0; }
    uint16_t u16() { return static_cast<uint16_t>(num(2)); }
    int16_t i16() { return static_cast<int16_t>(num(2)); }
    uint32_t u32() { return static_cast<uint32_t>(num(4)); }
    int32_t i32() { return static_cast<int32_t>(num(4)); }
    uint64_t u64() { return num(8); }
    int64_t i64() { return static_cast<int64_t>(num(8)); }
    float f32();
    double f64();

    bool bytes(void* dst, size_t n) { return raw(dst, n); }
    // A NUL-terminated string; the terminator is consumed.
    bool cstr(std::string& out);
    // A Unity string: int32 length, bytes, then align to 4.
    bool aligned_string(std::string& out);
    // Zero-copy view into the reader's buffer for a Unity string (valid while the backing buffer lives).
    bool aligned_string_view(const char*& data, uint32_t& len);

private:
    bool raw(void* dst, size_t n);
    uint64_t num(int n);

    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    size_t pos_ = 0;
    bool big_ = false;
    bool failed_ = false;
    Stream* stream_ = nullptr;
};

// Joins a directory and a relative path with '/'.
std::string join_path(const std::string& dir, const std::string& rel);
// The part of a path after the last '/' or '\\'.
std::string base_name(const std::string& path);
std::string to_lower(std::string s);

}  // namespace radical::serialize
