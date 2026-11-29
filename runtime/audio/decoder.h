// Sample decoders for FSB5 sounds: PCM (8, 16, float) and Vorbis. Portable C++.
//
// A decoder reads its sound's bytes through Bytes, which is either memory (the bank kept in
// memory, or PCM decoded at load) or a range of a file shared between streams. Output is
// interleaved float in [-1, 1], at the sound's own rate and channel count.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "audio/fsb5.h"

namespace radical::serialize {
class IFile;
}

namespace radical::audio {

class Bytes {
public:
    virtual ~Bytes() = default;
    virtual uint64_t size() const = 0;
    // Reads exactly len bytes at offset (relative to the range). False past the end or on error.
    virtual bool read(uint64_t offset, void* dst, size_t len) = 0;
    // True when reads never touch a file, so the mixer thread may decode from it.
    virtual bool in_memory() const = 0;
    // Memory ranges: the bytes themselves, else null.
    virtual const uint8_t* data() const { return nullptr; }
};

class MemoryBytes : public Bytes {
public:
    explicit MemoryBytes(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {}
    uint64_t size() const override { return bytes_.size(); }
    bool read(uint64_t offset, void* dst, size_t len) override;
    bool in_memory() const override { return true; }
    const uint8_t* data() const override { return bytes_.data(); }

private:
    std::vector<uint8_t> bytes_;
};

// A file opened once and read from any thread (reads are serialized).
class SharedFile {
public:
    explicit SharedFile(std::unique_ptr<serialize::IFile> file);
    ~SharedFile();
    uint64_t size() const;
    bool read(uint64_t offset, void* dst, size_t len);

private:
    std::unique_ptr<serialize::IFile> file_;
    std::mutex mutex_;
};

class FileBytes : public Bytes {
public:
    FileBytes(std::shared_ptr<SharedFile> file, uint64_t offset, uint64_t size)
        : file_(std::move(file)), offset_(offset), size_(size) {}
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override;
    bool in_memory() const override { return false; }

private:
    std::shared_ptr<SharedFile> file_;
    uint64_t offset_, size_;
};

class Decoder {
public:
    virtual ~Decoder() = default;
    // Decodes up to `frames` frames into out (frames * channels floats). Returns the frames
    // written: fewer only at the end of the sound, 0 at the end or on an error (see failed()).
    virtual int64_t read(float* out, int64_t frames) = 0;
    // Moves to a frame; the next read starts there. False if it can't.
    virtual bool seek(int64_t frame) = 0;
    int channels() const { return channels_; }
    int rate() const { return rate_; }
    int64_t length() const { return length_; }  // frames
    int64_t position() const { return position_; }
    bool failed() const { return failed_; }

protected:
    int channels_ = 0, rate_ = 0;
    int64_t length_ = 0, position_ = 0;
    bool failed_ = false;
};

// A decoder for `sound`, whose data (only the sound's data range, not the whole bank) is
// `data`. Null for codecs we don't decode; *error says why.
std::unique_ptr<Decoder> make_decoder(const Fsb5Sound& sound, std::shared_ptr<Bytes> data, std::string* error);

// True for the codecs make_decoder handles.
bool can_decode(Codec c);

// Vorbis headers for an FSB5 stream: the identification, comment and setup packets. FSB5
// stores only the setup header's CRC-32. We rebuild the headers with libvorbis's own encoder:
// for the stream's channels and rate, the encoder's setup header at some VBR quality has
// exactly that CRC (FMOD encodes with libvorbis). Results are cached; thread-safe.
struct VorbisHeaders {
    std::vector<uint8_t> ident, comment, setup;
    float quality = 0;
};
std::shared_ptr<const VorbisHeaders> vorbis_headers(int channels, int rate, uint32_t crc);

uint32_t crc32(const uint8_t* data, size_t size);

}  // namespace radical::audio
