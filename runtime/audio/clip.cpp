#include "audio/clip.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/log.h"

namespace radical::audio {

namespace {

// A sub-range of another Bytes (the sound's data inside a bank held in memory).
class SliceBytes : public Bytes {
public:
    SliceBytes(std::shared_ptr<Bytes> base, uint64_t offset, uint64_t size)
        : base_(std::move(base)), offset_(offset), size_(size) {}
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        return base_->read(offset_ + offset, dst, len);
    }
    bool in_memory() const override { return base_->in_memory(); }
    const uint8_t* data() const override {
        const uint8_t* d = base_->data();
        return d ? d + offset_ : nullptr;
    }

private:
    std::shared_ptr<Bytes> base_;
    uint64_t offset_, size_;
};

}  // namespace

std::shared_ptr<ClipAudio> ClipAudio::load(const std::string& name, std::shared_ptr<Bytes> bank, LoadType load_type,
                                           std::string* error, double* file_seconds) {
    double unused = 0;
    double& file_time = file_seconds ? *file_seconds : unused;
    auto read = [&](uint64_t offset, void* dst, size_t len) {
        const double t0 = now_seconds();
        const bool ok = bank->read(offset, dst, len);
        file_time += now_seconds() - t0;
        return ok;
    };
    std::vector<uint8_t> head(std::min<uint64_t>(bank->size(), 4096));
    if (!read(0, head.data(), head.size())) {
        if (error) *error = "cannot read the bank header";
        return nullptr;
    }
    Fsb5Sound s;
    size_t need = 0;
    if (!parse_fsb5(head.data(), head.size(), bank->size(), s, error, &need)) {
        if (need <= head.size() || need > bank->size()) return nullptr;
        head.resize(need);
        if (!read(0, head.data(), head.size()) || !parse_fsb5(head.data(), head.size(), bank->size(), s, error))
            return nullptr;
    }
    if (!can_decode(s.codec)) {
        if (error) *error = std::string("codec ") + codec_name(s.codec) + " is not decoded";
        return nullptr;
    }
    auto clip = std::shared_ptr<ClipAudio>(new ClipAudio());
    clip->name_ = name;
    clip->original_codec_ = s.codec;
    clip->load_type_ = load_type;

    std::shared_ptr<Bytes> data;
    if (load_type == LoadType::Streaming) {
        data = std::make_shared<SliceBytes>(bank, s.data_offset, s.data_size);
    } else {
        std::vector<uint8_t> bytes(size_t(s.data_size));
        if (!read(s.data_offset, bytes.data(), bytes.size())) {
            if (error) *error = "cannot read the sound data";
            return nullptr;
        }
        data = std::make_shared<MemoryBytes>(std::move(bytes));
    }

    if (load_type == LoadType::DecompressOnLoad && s.codec != Codec::PCM16) {
        // Decode now, keep PCM16 (as FMOD does for decompressed samples).
        std::unique_ptr<Decoder> dec = make_decoder(s, data, error);
        if (!dec) return nullptr;
        std::vector<int16_t> pcm(size_t(dec->length()) * size_t(s.channels));
        std::vector<float> buf(4096 * size_t(s.channels));
        size_t at = 0;
        for (int64_t n; (n = dec->read(buf.data(), 4096)) > 0;) {
            for (size_t i = 0; i < size_t(n) * size_t(s.channels) && at < pcm.size(); i++) {
                float v = std::clamp(buf[i], -1.0f, 1.0f) * 32767.0f;
                pcm[at++] = int16_t(std::lrint(v));
            }
        }
        std::vector<uint8_t> bytes(pcm.size() * 2);
        std::memcpy(bytes.data(), pcm.data(), bytes.size());
        data = std::make_shared<MemoryBytes>(std::move(bytes));
        s.codec = Codec::PCM16;
        s.vorbis_seek.clear();
    }
    clip->sound_ = s;
    clip->data_ = std::move(data);
    return clip;
}

std::shared_ptr<ClipAudio> ClipAudio::from_pcm16(const std::string& name, std::vector<int16_t> samples, int channels,
                                                 int rate) {
    if (channels < 1 || channels > kMaxChannels || rate <= 0) return nullptr;
    auto clip = std::shared_ptr<ClipAudio>(new ClipAudio());
    clip->name_ = name;
    clip->original_codec_ = Codec::PCM16;
    clip->load_type_ = LoadType::DecompressOnLoad;
    clip->sound_.codec = Codec::PCM16;
    clip->sound_.channels = channels;
    clip->sound_.rate = rate;
    clip->sound_.samples = int64_t(samples.size()) / channels;
    clip->sound_.data_size = samples.size() * 2;
    std::vector<uint8_t> bytes(samples.size() * 2);
    std::memcpy(bytes.data(), samples.data(), bytes.size());
    clip->data_ = std::make_shared<MemoryBytes>(std::move(bytes));
    return clip;
}

std::unique_ptr<Decoder> ClipAudio::open(int64_t frame) const {
    std::string error;
    std::unique_ptr<Decoder> d = make_decoder(sound_, data_, &error);
    if (d && frame > 0 && !d->seek(frame)) d.reset(), error = "seek failed";
    if (!d && !open_failed_logged_) {
        open_failed_logged_ = true;
        RERROR("audio", "clip '%s': cannot decode: %s", name_.c_str(), error.c_str());
    }
    return d;
}

}  // namespace radical::audio
