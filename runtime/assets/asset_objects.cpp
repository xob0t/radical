#include "assets/asset_objects.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "assets/assets.h"
#include "audio/audio.h"
#include "core/log.h"
#include "serialize/asset_db.h"
#include "serialize/serialized_file.h"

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

// Large serialized TextAssets (> 64 KiB) keep only their file slice so multi-MB PNGs/data aren't pinned
// in the C heap forever. Reads only the first <= 512 bytes to parse m_Name and m_Script's offset/size.
bool try_load_lazy_text_asset(ser::ObjectHandle h, TextAsset*& out) {
    constexpr uint32_t kLazyThreshold = 64 * 1024;
    if (!h.file || !h.info || h.size() <= kLazyThreshold) return false;
    const ser::TypeLayout& l = h.file->layout(*h.info);
    if (!l.tree || l.tree->nodes.empty()) return false;
    const uint32_t c0 = l.tree->first_child(0);
    if (c0 == ser::kNoNode || std::strcmp(l.tree->name(c0), "m_Name") != 0 || l.tree->nodes[c0].prim != ser::Prim::String)
        return false;
    const uint32_t c1 = l.tree->next_sibling(0, c0);
    if (c1 == ser::kNoNode || std::strcmp(l.tree->name(c1), "m_Script") != 0) return false;
    const ser::Prim p1 = l.tree->nodes[c1].prim;
    if (p1 != ser::Prim::String && p1 != ser::Prim::TypelessData) return false;

    uint8_t head[512];
    const uint32_t obj_size = h.size();
    const uint64_t obj_offset = h.offset();
    const size_t head_len = std::min<size_t>(obj_size, sizeof head);
    if (!h.file->read_range(obj_offset, head, head_len)) return false;
    ser::ByteReader r(head, head_len, h.file->big_endian());
    std::string name;
    if (!r.aligned_string(name)) return false;
    const int32_t script_len = r.i32();
    if (!r.ok() || script_len < 0) return false;
    const uint64_t rel_off = r.pos();
    if (rel_off + uint64_t(script_len) > obj_size) return false;

    auto* t = new TextAsset();
    t->name = std::move(name);
    t->lazy_file = h.file;
    t->lazy_offset = obj_offset + rel_off;
    t->lazy_size = uint32_t(script_len);
    out = t;
    return true;
}

Object* load_text_asset(ser::ObjectHandle h) {
    TextAsset* lazy = nullptr;
    if (try_load_lazy_text_asset(h, lazy)) return lazy;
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
    c->resource_file = h.file;
    c->compression_format = d.compression_format;
    audio::clip_loaded(c);  // preloadAudioData: the clip's data loads with it
    return c;
}

const bool g_registered = (assets::register_factory(ClassID::TextAsset, load_text_asset),
                           assets::register_factory(ClassID::AudioClip, load_audio_clip), true);

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

}  // namespace

bool TextAsset::read_bytes(void* dst, size_t max_len) const {
    const size_t n = byte_size();
    if (max_len < n) return false;
    if (n == 0) return true;
    if (lazy_file) return lazy_file->read_range(lazy_offset, dst, n);
    std::memcpy(dst, bytes.data(), n);
    return true;
}

bool TextAsset::read_slice(uint64_t rel_offset, void* dst, size_t len) const {
    const size_t n = byte_size();
    if (rel_offset > n || len > n - rel_offset) return false;
    if (len == 0) return true;
    if (lazy_file) return lazy_file->read_range(lazy_offset + rel_offset, dst, len);
    std::memcpy(dst, bytes.data() + rel_offset, len);
    return true;
}

void AudioClip::on_retire() {
    audio::clip_gone(this);
    resource_file = nullptr;
}

AudioClip::~AudioClip() {
    begin_destroy();
    if (!retired_) audio::clip_gone(this);
}

int64_t AudioClip::samples() {
    if (samples_ != -2) return samples_;
    samples_ = -1;
    // FSB5: "FSB5", version, subsong count, sample header size, ... then per subsong a 64-bit
    // packed header whose bits 34..63 are the sample count (vgmstream's fsb5.c layout).
    u::StreamRef head = resource;
    if (head.size > 0x48) head.size = 0x48;
    std::vector<uint8_t> b;
    if (!assets::db().read_stream(resource_file, head, b) || b.size() < 0x48 || std::memcmp(b.data(), "FSB5", 4) != 0) {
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
