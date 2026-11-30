// The playable data of one AudioClip, loaded by Unity's load type. Portable C++.
//
//   DecompressOnLoad    the sound is decoded at load and kept as PCM16 in memory
//   CompressedInMemory  the sound's bytes are kept in memory and decoded per voice as it plays
//   Streaming           nothing is read at load beyond the header; each voice reads the file
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "audio/decoder.h"
#include "audio/fsb5.h"

namespace radical::audio {

enum class LoadType : int32_t { DecompressOnLoad = 0, CompressedInMemory = 1, Streaming = 2 };

class ClipAudio {
public:
    // `bank` is the clip's whole FSB5 bank (a file range for streaming clips). `file_seconds`, if given, gets the
    // time its reads of the bank took.
    static std::shared_ptr<ClipAudio> load(const std::string& name, std::shared_ptr<Bytes> bank, LoadType load_type,
                                           std::string* error, double* file_seconds = nullptr);
    // Wraps already-decoded interleaved PCM16 (tests, synthetic clips). Null for 0 or more than
    // kMaxChannels channels.
    static std::shared_ptr<ClipAudio> from_pcm16(const std::string& name, std::vector<int16_t> samples, int channels,
                                                 int rate);

    // A decoder positioned at `frame`. Null on an error (logged once per clip).
    std::unique_ptr<Decoder> open(int64_t frame) const;

    const std::string& name() const { return name_; }
    int channels() const { return sound_.channels; }
    int rate() const { return sound_.rate; }
    int64_t length() const { return sound_.samples; }
    Codec codec() const { return original_codec_; }
    LoadType load_type() const { return load_type_; }
    // True when playing never reads a file, so the mixer thread can decode it itself.
    bool in_memory() const { return data_->in_memory(); }
    uint64_t memory_bytes() const { return data_->in_memory() ? data_->size() : 0; }

private:
    std::string name_;
    Fsb5Sound sound_;  // as played (PCM16 after decompress-on-load)
    Codec original_codec_ = Codec::None;
    LoadType load_type_ = LoadType::Streaming;
    std::shared_ptr<Bytes> data_;  // the sound's data range only
    mutable bool open_failed_logged_ = false;
};

}  // namespace radical::audio
