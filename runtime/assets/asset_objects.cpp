#include "assets/asset_objects.h"

#include <cstddef>
#include <cstring>

#include "assets/assets.h"
#include "audio/audio.h"
#include "core/log.h"

namespace radical {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

// AudioClip as read here: the loader's binding plus m_Ambisonic, uncached (930 clips).
struct ClipData {
    std::string name;
    int32_t load_type = 0;
    int32_t channels = 0;
    int32_t frequency = 0;
    int32_t bits_per_sample = 0;
    float length = 0;
    bool preload_audio_data = true;
    bool load_in_background = false;
    bool ambisonic = false;
    u::StreamRef resource;
    int32_t compression_format = 0;
};
#define CF(path, kind, member) \
    ser::Field { path, ser::FieldKind::kind, static_cast<uint32_t>(offsetof(ClipData, member)) }
const ser::Field kClipFields[] = {
    CF("m_Name", String, name),
    CF("m_LoadType", I32, load_type),
    CF("m_Channels", I32, channels),
    CF("m_Frequency", I32, frequency),
    CF("m_BitsPerSample", I32, bits_per_sample),
    CF("m_Length", F32, length),
    CF("m_PreloadAudioData", Bool, preload_audio_data),
    CF("m_LoadInBackground", Bool, load_in_background),
    ser::Field{"m_Ambisonic", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(ClipData, ambisonic)), nullptr,
               nullptr, true},
    ser::Field{"m_Resource", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(ClipData, resource)),
               &u::StreamRef::kFields},
    CF("m_CompressionFormat", I32, compression_format),
};
#undef CF
const ser::FieldTable kClipTable = {"AudioClip (assets)", kClipFields, sizeof(kClipFields) / sizeof(kClipFields[0])};

Object* load_text_asset(ser::ObjectHandle h) {
    u::TextAsset data;
    if (!assets::db().load_into(h, u::TextAsset::kFields, &data)) return nullptr;
    auto* t = new TextAsset();
    t->name = std::move(data.name);
    t->bytes = std::move(data.bytes);
    return t;
}

Object* load_audio_clip(ser::ObjectHandle h) {
    ClipData d;
    if (!assets::db().load_into(h, kClipTable, &d)) return nullptr;
    auto* c = new AudioClip();
    c->name = std::move(d.name);
    c->load_type = d.load_type;
    c->channels = d.channels;
    c->frequency = d.frequency;
    c->bits_per_sample = d.bits_per_sample;
    c->length = d.length;
    c->preload_audio_data = d.preload_audio_data;
    c->load_in_background = d.load_in_background;
    c->ambisonic = d.ambisonic;
    c->resource = d.resource;
    c->compression_format = d.compression_format;
    audio::clip_loaded(c);  // preloadAudioData: the clip's data loads with it
    return c;
}

const bool g_registered = (assets::register_factory(ClassID::TextAsset, load_text_asset),
                           assets::register_factory(ClassID::AudioClip, load_audio_clip), true);

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

}  // namespace

AudioClip::~AudioClip() {
    begin_destroy();
    audio::clip_gone(this);
}

int64_t AudioClip::samples() {
    if (samples_ != -2) return samples_;
    samples_ = -1;
    // FSB5: "FSB5", version, subsong count, sample header size, ... then per subsong a 64-bit
    // packed header whose bits 34..63 are the sample count (vgmstream's fsb5.c layout).
    u::StreamRef head = resource;
    if (head.size > 0x48) head.size = 0x48;
    std::vector<uint8_t> b;
    if (!assets::db().read_stream(head, b) || b.size() < 0x48 || std::memcmp(b.data(), "FSB5", 4) != 0) {
        RWARN("assets", "AudioClip %s: no FSB5 header in %s; samples unknown", name.c_str(), resource.path.c_str());
        return samples_;
    }
    uint32_t version = le32(&b[4]);
    size_t base = version == 0 ? 0x40 : 0x3c;
    uint64_t mode = uint64_t(le32(&b[base])) | uint64_t(le32(&b[base + 4])) << 32;
    samples_ = int64_t((mode >> 34) & 0x3fffffffu);
    return samples_;
}

}  // namespace radical
