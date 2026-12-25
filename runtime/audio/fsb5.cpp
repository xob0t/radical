#include "audio/fsb5.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>

#include "audio/decoder.h"
#include "core/mutex.h"

namespace radical::audio {

namespace {

constexpr std::array<uint8_t, 256> make_bit_rev_table() {
    std::array<uint8_t, 256> t{};
    for (int i = 0; i < 256; i++) {
        uint8_t b = uint8_t(i);
        uint8_t r = 0;
        for (int bit = 0; bit < 8; bit++) {
            r = uint8_t((r << 1) | (b & 1u));
            b >>= 1;
        }
        t[size_t(i)] = r;
    }
    return t;
}

constexpr std::array<uint8_t, 256> kBitRev = make_bit_rev_table();

void decrypt_in_place(uint8_t* dst, size_t len, uint64_t key_offset, uint64_t offset, const uint8_t* key,
                      size_t key_len) {
    if (!dst || len == 0 || !key || key_len == 0) return;
    const uint64_t kl = uint64_t(key_len);
    const uint64_t a = key_offset % kl;
    const uint64_t b = offset % kl;
    size_t ki = size_t(a >= kl - b ? a - (kl - b) : a + b);
    for (size_t j = 0; j < len; j++) {
        dst[j] = kBitRev[dst[j]] ^ key[ki];
        if (++ki == key_len) ki = 0;
    }
}

bool matches_encrypted_fsb5_magic(const uint8_t magic[4], std::string_view key) {
    if (key.empty()) return false;
    uint8_t dec[4];
    std::memcpy(dec, magic, 4);
    decrypt_in_place(dec, 4, 0, 0, reinterpret_cast<const uint8_t*>(key.data()), key.size());
    return std::memcmp(dec, "FSB5", 4) == 0;
}

struct Fsb5KeyStore {
    platform::Mutex mutex;
    std::shared_ptr<const std::vector<uint8_t>> key;
    std::atomic<uint64_t> generation{0};
};

Fsb5KeyStore& key_store() {
    static Fsb5KeyStore* s = new Fsb5KeyStore();
    return *s;
}

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | uint64_t(le32(p + 4)) << 32; }

bool fail(std::string* error, const char* what) {
    if (error) *error = what;
    return false;
}

bool parse_sound_record(const uint8_t* d, uint64_t& e, uint64_t header_end, Codec codec, Fsb5Sound& out,
                        uint64_t& rel_offset, std::string* error) {
    out = Fsb5Sound();
    if (e > header_end || header_end - e < 8) return fail(error, "FSB5 sample header past the sample headers");
    const uint64_t packed = le64(d + e);
    e += 8;
    bool next = packed & 1;
    static const int kRates[] = {4000, 8000, 11000, 11025, 16000, 22050, 24000, 32000, 44100, 48000, 96000};
    const uint32_t rate_index = uint32_t(packed >> 1) & 0xf;
    out.rate = rate_index < sizeof(kRates) / sizeof(kRates[0]) ? kRates[rate_index] : 0;
    static const int kChannels[] = {1, 2, 6, 8};
    out.channels = kChannels[(packed >> 5) & 3];
    rel_offset = ((packed >> 7) & 0x7ffffffu) * 32;
    out.samples = int64_t(packed >> 34);
    out.codec = codec;

    // Extra chunks: 32-bit header (bit 0 more follow, bits 1..24 size, 25..31 type), then data.
    uint32_t layers = 1;
    while (next) {
        if (e > header_end || header_end - e < 4) return fail(error, "FSB5 extra chunk past the sample headers");
        const uint32_t c = le32(d + e);
        next = c & 1;
        const uint32_t csize = (c >> 1) & 0xffffff;
        const uint32_t type = (c >> 25) & 0x7f;
        const uint8_t* body = d + e + 4;
        if (uint64_t(csize) > header_end - (e + 4)) return fail(error, "FSB5 extra chunk too long");
        switch (type) {
            case 1:  // channels
                if (csize >= 1) out.channels = body[0];
                break;
            case 2:  // sample rate
                if (csize >= 4) {
                    const uint32_t raw_rate = le32(body);
                    if (raw_rate == 0 || raw_rate > uint32_t(kMaxSampleRate))
                        return fail(error, "FSB5 sound has out-of-range sample rate");
                    out.rate = int(raw_rate);
                }
                break;
            case 3:  // loop points, end inclusive
                if (csize >= 8) {
                    out.has_loop = true;
                    out.loop_start = le32(body);
                    out.loop_end = int64_t(le32(body + 4)) + 1;
                }
                break;
            case 11:  // Vorbis: setup CRC, then the seek table's byte size and (sample, offset) pairs
                if (csize >= 4) out.vorbis_crc = le32(body);
                if (csize >= 8) {
                    uint32_t table = le32(body + 4);
                    if (table > csize - 8) table = csize - 8;
                    for (uint32_t i = 0; i + 8 <= table; i += 8)
                        out.vorbis_seek.push_back({le32(body + 8 + i), le32(body + 12 + i)});
                }
                break;
            case 14:  // 0x0e: multichannel Vorbis intra-layers (total channels = base channels * layers)
                if (csize >= 4) {
                    layers = le32(body);
                    if (layers == 0 || layers > uint32_t(kMaxChannels))
                        return fail(error, "FSB5 sound has invalid channel layer count");
                }
                break;
            default: break;
        }
        e += 4 + uint64_t(csize);
    }

    if (out.channels <= 0 || out.rate <= 0) return fail(error, "FSB5 sound without channels or rate");
    if (out.rate > kMaxSampleRate) return fail(error, "FSB5 sound has out-of-range sample rate");
    if (uint64_t(out.channels) * uint64_t(layers) > uint64_t(kMaxChannels))
        return fail(error, "FSB5 sound has more than 8 channels");
    out.channels *= int(layers);
    if (out.samples < 0) return fail(error, "FSB5 sound with a negative length");
    return true;
}

void trim_vorbis_seek(Fsb5Sound& s) {
    s.vorbis_seek.erase(std::remove_if(s.vorbis_seek.begin(), s.vorbis_seek.end(),
                                       [&](const VorbisSeekEntry& se) { return uint64_t(se.offset) >= s.data_size; }),
                        s.vorbis_seek.end());
}

bool ascii_eq(const std::string& a, const std::string& b, bool ignore_case) {
    if (a.size() != b.size()) return false;
    if (!ignore_case) return a == b;
    for (size_t i = 0; i < a.size(); i++) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

struct ParsedPath {
    bool absolute = false;
    bool win_drive = false;
    std::string prefix;  // "/", "C:/", "ux0:", etc.
    std::vector<std::string> segments;

    std::string join() const {
        std::string out = prefix;
        for (size_t i = 0; i < segments.size(); i++) {
            if (i > 0 || (!out.empty() && out.back() != '/' && out.back() != ':')) out += '/';
            out += segments[i];
        }
        return out;
    }
};

bool parse_path(const std::string& raw, bool is_root, ParsedPath& out, std::string* error) {
    out = ParsedPath();
    if (raw.empty()) return fail(error, "empty path");
    std::string p;
    p.reserve(raw.size());
    for (char ch : raw) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u < 0x20u) return fail(error, "control character in path");
        p.push_back(ch == '\\' ? '/' : ch);
    }
    // Reject UNC paths and Win32 device namespaces (\\server\share, \\?\..., \\.\...).
    if (p.size() >= 2 && p[0] == '/' && p[1] == '/') return fail(error, "UNC or device path not allowed");
    if (!is_root && p.back() == '/') return fail(error, "bank path must name a file, not a directory");

    size_t pos = 0;
    const size_t first_slash = p.find('/');
    const size_t first_colon = p.find(':');
    if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') {
        // Windows drive prefix: require "X:/..." (reject drive-relative "X:foo").
        if (p.size() < 3 || p[2] != '/') return fail(error, "drive-relative path not allowed");
        out.absolute = true;
        out.win_drive = true;
        out.prefix = p.substr(0, 3);
        pos = 3;
    } else if (first_colon != std::string::npos && (first_slash == std::string::npos || first_colon < first_slash)) {
        // Vita device prefix (e.g. "ux0:", "app0:") must be purely alphanumeric and at least 2 chars.
        if (first_colon < 2) return fail(error, "invalid device prefix in path");
        for (size_t i = 0; i < first_colon; i++) {
            if (!std::isalnum(static_cast<unsigned char>(p[i]))) return fail(error, "invalid device prefix in path");
        }
        out.absolute = true;
        pos = first_colon + 1;
        out.prefix = p.substr(0, pos);
        if (pos < p.size() && p[pos] == '/') {
            out.prefix += '/';
            pos++;
        }
    } else if (p[0] == '/') {
        out.absolute = true;
        out.prefix = "/";
        pos = 1;
    }

    // Reject any remaining ':' (NTFS alternate data streams or malformed colons).
    if (p.find(':', pos) != std::string::npos) return fail(error, "colon not allowed in path");

    while (pos < p.size()) {
        size_t slash = p.find('/', pos);
        if (slash == std::string::npos) slash = p.size();
        const std::string seg = p.substr(pos, slash - pos);
        pos = slash + 1;
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") return fail(error, "path traversal ('..') not allowed");
        out.segments.push_back(seg);
    }
    if (!is_root && out.segments.empty()) return fail(error, "bank path has no file name");
    return true;
}

bool path_within_root(const ParsedPath& path, const ParsedPath& root) {
    if (!path.absolute || !root.absolute) return false;
    const bool ignore_case = path.win_drive || root.win_drive;
#ifdef _WIN32
    const bool seg_ignore_case = true;
#else
    const bool seg_ignore_case = ignore_case;
#endif
    // Normalize Vita "ux0:" vs "ux0:/" prefix equality when comparing roots.
    auto strip_trailing_slash = [](std::string s) {
        if (s.size() > 1 && s.back() == '/' && s[s.size() - 2] == ':') s.pop_back();
        return s;
    };
    if (!ascii_eq(strip_trailing_slash(path.prefix), strip_trailing_slash(root.prefix), ignore_case || seg_ignore_case))
        return false;
    if (path.segments.size() <= root.segments.size()) return false;
    for (size_t i = 0; i < root.segments.size(); i++) {
        if (!ascii_eq(path.segments[i], root.segments[i], seg_ignore_case)) return false;
    }
    return true;
}

}  // namespace

const char* codec_name(Codec c) {
    switch (c) {
        case Codec::None: return "none";
        case Codec::PCM8: return "PCM8";
        case Codec::PCM16: return "PCM16";
        case Codec::PCM24: return "PCM24";
        case Codec::PCM32: return "PCM32";
        case Codec::PCMFloat: return "PCMFLOAT";
        case Codec::GCADPCM: return "GCADPCM";
        case Codec::IMAADPCM: return "IMAADPCM";
        case Codec::VAG: return "VAG";
        case Codec::HEVAG: return "HEVAG";
        case Codec::XMA: return "XMA";
        case Codec::MPEG: return "MPEG";
        case Codec::CELT: return "CELT";
        case Codec::AT9: return "AT9";
        case Codec::XWMA: return "XWMA";
        case Codec::Vorbis: return "VORBIS";
        case Codec::FADPCM: return "FADPCM";
        case Codec::Opus: return "OPUS";
    }
    return "unknown";
}

bool parse_fsb5(const uint8_t* d, size_t size, uint64_t bank_size, Fsb5Sound& out, std::string* error, size_t* need) {
    out = Fsb5Sound();
    if (need) *need = 0;
    if (size < kFsb5MinHeader) {
        if (need) *need = kFsb5MinHeader;
        return fail(error, "short FSB5 header");
    }
    if (std::memcmp(d, "FSB5", 4) != 0) return fail(error, "not an FSB5 bank");
    const uint32_t version = le32(d + 0x04);
    const uint32_t sounds = le32(d + 0x08);
    const uint32_t sample_headers = le32(d + 0x0c);
    const uint32_t name_table = le32(d + 0x10);
    const uint32_t data_size = le32(d + 0x14);
    const uint32_t mode = le32(d + 0x18);
    const uint64_t base = version == 0 ? 0x40 : 0x3c;
    if (sounds == 0) return fail(error, "FSB5 bank without sounds");
    if (sounds > kMaxFsb5Sounds) return fail(error, "FSB5 bank exceeds maximum sound count");
    // At least one whole sample record (its 8-byte packed header; extra chunks are checked as read).
    if (sample_headers < 8) return fail(error, "FSB5 sample headers too short for one sound");
    const uint64_t header_end = base + uint64_t(sample_headers);
    if (header_end > kMaxFsb5HeaderBytes) return fail(error, "FSB5 sample headers exceed maximum metadata size");
    if (bank_size && header_end > bank_size) return fail(error, "FSB5 sample headers past the bank");
    if (header_end > size) {
        if (need && header_end <= SIZE_MAX) *need = size_t(header_end);
        return fail(error, "short FSB5 sample headers");
    }
    const uint64_t data_start = header_end + uint64_t(name_table);

    uint64_t e = base;
    uint64_t offset = 0;
    try {
        if (!parse_sound_record(d, e, header_end, Codec(mode), out, offset, error)) return false;
    } catch (const std::bad_alloc&) {
        out = Fsb5Sound();
        return fail(error, "out of memory parsing FSB5 sample headers");
    }

    // Data range: up to the next sound's offset, or the end of the data section; all of it
    // inside the declared data section, and the data section inside the bank.
    uint64_t end = data_size;
    if (sounds > 1 && e + 8 <= header_end) {
        const uint64_t next_offset = ((le64(d + e) >> 7) & 0x7ffffffu) * 32;
        if (next_offset > data_size) return fail(error, "FSB5 next sound's offset past the data section");
        if (next_offset > offset) end = next_offset;
    }
    if (offset > end) return fail(error, "FSB5 sound data offset past the data");
    out.data_offset = data_start + offset;
    out.data_size = end - offset;
    if (bank_size && (data_start > bank_size || uint64_t(data_size) > bank_size - data_start))
        return fail(error, "FSB5 data section past the bank");
    // Seek points past the sound's data are useless; drop them so a seek never starts there.
    trim_vorbis_seek(out);
    return true;
}

bool parse_fsb5_all(const uint8_t* d, size_t size, uint64_t bank_size, Fsb5Bank& out, std::string* error,
                    size_t* need) {
    out = Fsb5Bank();
    if (need) *need = 0;
    if (size < kFsb5MinHeader) {
        if (need) *need = kFsb5MinHeader;
        return fail(error, "short FSB5 header");
    }
    if (std::memcmp(d, "FSB5", 4) != 0) return fail(error, "not an FSB5 bank");
    const uint32_t version = le32(d + 0x04);
    const uint32_t sounds = le32(d + 0x08);
    const uint32_t sample_headers = le32(d + 0x0c);
    const uint32_t name_table = le32(d + 0x10);
    const uint32_t data_size = le32(d + 0x14);
    const uint32_t mode = le32(d + 0x18);
    const uint64_t base = version == 0 ? 0x40 : 0x3c;
    if (sounds == 0) return fail(error, "FSB5 bank without sounds");
    if (sounds > kMaxFsb5Sounds) return fail(error, "FSB5 bank exceeds maximum sound count");
    if (uint64_t(sample_headers) < uint64_t(sounds) * 8u)
        return fail(error, "FSB5 sample headers too short for declared sounds");
    const uint64_t header_end = base + uint64_t(sample_headers);
    if (header_end > kMaxFsb5HeaderBytes) return fail(error, "FSB5 sample headers exceed maximum metadata size");
    if (bank_size && header_end > bank_size) return fail(error, "FSB5 sample headers past the bank");
    if (header_end > size) {
        if (need && header_end <= SIZE_MAX) *need = size_t(header_end);
        return fail(error, "short FSB5 sample headers");
    }
    const uint64_t data_start = header_end + uint64_t(name_table);
    if (bank_size && (data_start > bank_size || uint64_t(data_size) > bank_size - data_start))
        return fail(error, "FSB5 data section past the bank");

    out.version = version;
    out.codec = Codec(mode);
    out.data_start = data_start;
    out.data_size = data_size;
    out.total_size = data_start + uint64_t(data_size);
    std::vector<uint64_t> rel_offsets;
    try {
        out.sounds.resize(sounds);
        rel_offsets.assign(sounds, 0);
        uint64_t e = base;
        for (uint32_t i = 0; i < sounds; i++) {
            if (!parse_sound_record(d, e, header_end, out.codec, out.sounds[i], rel_offsets[i], error)) {
                out = Fsb5Bank();
                return false;
            }
            if (rel_offsets[i] > data_size) {
                out = Fsb5Bank();
                return fail(error, "FSB5 sound data offset past the data");
            }
        }
    } catch (const std::bad_alloc&) {
        out = Fsb5Bank();
        return fail(error, "out of memory parsing FSB5 sample headers");
    }

    for (uint32_t i = 0; i < sounds; i++) {
        const uint64_t rel = rel_offsets[i];
        uint64_t end = data_size;
        if (i + 1 < sounds) {
            const uint64_t next_rel = rel_offsets[i + 1];
            if (next_rel < rel) {
                out = Fsb5Bank();
                return fail(error, "FSB5 sound offsets out of order");
            }
            end = next_rel;
        }
        Fsb5Sound& s = out.sounds[i];
        s.data_offset = data_start + rel;
        s.data_size = end - rel;
        trim_vorbis_seek(s);
    }
    return true;
}

Fsb5DecryptBytes::Fsb5DecryptBytes(std::shared_ptr<Bytes> base, uint64_t base_offset, uint64_t size,
                                   std::shared_ptr<const std::vector<uint8_t>> key, uint64_t key_offset)
    : base_(std::move(base)),
      base_offset_(base_offset),
      size_(size),
      key_(std::move(key)),
      key_offset_(key_offset) {}

Fsb5DecryptBytes::Fsb5DecryptBytes(std::shared_ptr<Bytes> base, uint64_t base_offset, uint64_t size,
                                   std::string_view key, uint64_t key_offset)
    : base_(std::move(base)),
      base_offset_(base_offset),
      size_(size),
      key_(key.empty() ? nullptr
                       : std::make_shared<const std::vector<uint8_t>>(
                             reinterpret_cast<const uint8_t*>(key.data()),
                             reinterpret_cast<const uint8_t*>(key.data()) + key.size())),
      key_offset_(key_offset) {}

bool Fsb5DecryptBytes::read(uint64_t offset, void* dst, size_t len) {
    if (offset > size_ || len > size_ - offset) return false;
    if (len == 0) return true;
    if (!base_ || !dst) return false;
    if (base_offset_ > UINT64_MAX - offset) return false;
    if (!base_->read(base_offset_ + offset, dst, len)) return false;
    if (key_ && !key_->empty()) {
        decrypt_in_place(static_cast<uint8_t*>(dst), len, key_offset_, offset, key_->data(), key_->size());
    }
    return true;
}

bool set_fsb5_decrypt_key(std::string_view key) {
    Fsb5KeyStore& ks = key_store();
    std::shared_ptr<const std::vector<uint8_t>> next;
    if (!key.empty()) {
        next = std::make_shared<const std::vector<uint8_t>>(
            reinterpret_cast<const uint8_t*>(key.data()),
            reinterpret_cast<const uint8_t*>(key.data()) + key.size());
    }
    std::lock_guard<platform::Mutex> lock(ks.mutex);
    const bool same = (!ks.key && !next) || (ks.key && next && *ks.key == *next);
    if (same) return false;
    ks.key = std::move(next);
    ks.generation.fetch_add(1, std::memory_order_release);
    return true;
}

std::shared_ptr<const std::vector<uint8_t>> fsb5_decrypt_key() {
    Fsb5KeyStore& ks = key_store();
    std::lock_guard<platform::Mutex> lock(ks.mutex);
    return ks.key;
}

uint64_t fsb5_decrypt_key_generation() {
    return key_store().generation.load(std::memory_order_acquire);
}

bool locate_fsb5(Bytes& file, Fsb5Location& out, std::string* error) {
    const std::shared_ptr<const std::vector<uint8_t>> key = fsb5_decrypt_key();
    const std::string_view key_view =
        (key && !key->empty()) ? std::string_view(reinterpret_cast<const char*>(key->data()), key->size())
                               : std::string_view{};
    return locate_fsb5(file, out, key_view, error);
}

bool locate_fsb5(Bytes& file, Fsb5Location& out, std::string_view key, std::string* error) {
    out = Fsb5Location();
    const uint64_t file_size = file.size();
    if (file_size < 12) return fail(error, "audio bank file too small");
    uint8_t hdr[12];
    if (!file.read(0, hdr, sizeof hdr)) return fail(error, "cannot read audio bank header");
    if (std::memcmp(hdr, "FSB5", 4) == 0) {
        out.offset = 0;
        out.size = file_size;
        out.encrypted = false;
        return true;
    }
    const bool is_riff = std::memcmp(hdr, "RIFF", 4) == 0;
    const bool is_fev = is_riff && std::memcmp(hdr + 8, "FEV ", 4) == 0;
    if (!is_fev) {
        if (matches_encrypted_fsb5_magic(hdr, key)) {
            out.offset = 0;
            out.size = file_size;
            out.encrypted = true;
            return true;
        }
        return fail(error, is_riff ? "RIFF container is not an FEV bank" : "not an FSB5 or RIFF FEV bank");
    }
    const uint32_t riff_size = le32(hdr + 4);
    if (riff_size < 4) return fail(error, "short RIFF FEV container");
    const uint64_t riff_end = std::min<uint64_t>(file_size, uint64_t(8) + uint64_t(riff_size));

    uint64_t pos = 12;
    uint32_t chunks_seen = 0;
    while (pos <= riff_end && riff_end - pos >= 8) {
        if (++chunks_seen > kMaxRiffChunks) return fail(error, "RIFF FEV container has too many chunks");
        uint8_t ch[8];
        if (!file.read(pos, ch, sizeof ch)) return fail(error, "cannot read RIFF chunk header");
        const uint32_t csz = le32(ch + 4);
        const uint64_t data_pos = pos + 8;
        if (uint64_t(csz) > riff_end - data_pos) return fail(error, "truncated RIFF chunk");
        const uint64_t chunk_end = data_pos + uint64_t(csz);
        if (std::memcmp(ch, "SND ", 4) == 0) {
            // FMOD Studio aligns the embedded FSB5 bank inside "SND " to a 32-byte file boundary
            // (align_up(SND+8, 32)); also accept an unpadded FSB5 directly at SND+8.
            const uint64_t aligned = (data_pos + 31u) & ~uint64_t(31u);
            auto check_magic = [&](uint64_t at, bool encrypted) {
                if (at < data_pos || at > chunk_end || chunk_end - at < 4) return false;
                uint8_t magic[4];
                if (!file.read(at, magic, 4)) return false;
                return encrypted ? matches_encrypted_fsb5_magic(magic, key) : (std::memcmp(magic, "FSB5", 4) == 0);
            };
            // Always check plaintext first (zero overhead for unencrypted banks).
            if (check_magic(aligned, false)) {
                out.offset = aligned;
                out.size = chunk_end - aligned;
                out.encrypted = false;
                return true;
            }
            if (aligned != data_pos && check_magic(data_pos, false)) {
                out.offset = data_pos;
                out.size = chunk_end - data_pos;
                out.encrypted = false;
                return true;
            }
            if (!key.empty()) {
                if (check_magic(aligned, true)) {
                    out.offset = aligned;
                    out.size = chunk_end - aligned;
                    out.encrypted = true;
                    return true;
                }
                if (aligned != data_pos && check_magic(data_pos, true)) {
                    out.offset = data_pos;
                    out.size = chunk_end - data_pos;
                    out.encrypted = true;
                    return true;
                }
            }
            return fail(error, "RIFF SND chunk does not contain an FSB5 bank");
        }
        const uint64_t pad = uint64_t(csz) & 1u;
        if (pad > riff_end - chunk_end) break;
        pos = chunk_end + pad;
    }
    return fail(error, "RIFF FEV bank has no SND chunk");
}

bool parse_fsb5_bank(Bytes& file, Fsb5Bank& out, std::string* error, Fsb5Location* loc_out) {
    const std::shared_ptr<const std::vector<uint8_t>> key = fsb5_decrypt_key();
    const std::string_view key_view =
        (key && !key->empty()) ? std::string_view(reinterpret_cast<const char*>(key->data()), key->size())
                               : std::string_view{};
    return parse_fsb5_bank(file, out, key_view, error, loc_out);
}

bool parse_fsb5_bank(Bytes& file, Fsb5Bank& out, std::string_view key, std::string* error, Fsb5Location* loc_out) {
    out = Fsb5Bank();
    if (loc_out) *loc_out = Fsb5Location();
    Fsb5Location loc;
    if (!locate_fsb5(file, loc, key, error)) return false;
    if (loc.size < kFsb5MinHeader) return fail(error, "short FSB5 header");

    // Non-owning shared_ptr stays strictly within this call when wrapping encrypted FSB5 headers.
    std::unique_ptr<Fsb5DecryptBytes> decrypt_view;
    if (loc.encrypted) {
        std::shared_ptr<Bytes> non_owning(&file, [](Bytes*) {});
        decrypt_view = std::make_unique<Fsb5DecryptBytes>(std::move(non_owning), loc.offset, loc.size, key, 0);
    }
    auto read_bank = [&](uint64_t rel_offset, uint8_t* dst, size_t len) -> bool {
        return decrypt_view ? decrypt_view->read(rel_offset, dst, len) : file.read(loc.offset + rel_offset, dst, len);
    };

    std::vector<uint8_t> head(kFsb5MinHeader);
    if (!read_bank(0, head.data(), head.size())) return fail(error, "cannot read FSB5 header");

    size_t need = 0;
    if (!parse_fsb5_all(head.data(), head.size(), loc.size, out, error, &need)) {
        if (need <= head.size() || need > loc.size || need > kMaxFsb5HeaderBytes) return false;
        const size_t have = head.size();
        try {
            head.resize(need);
        } catch (const std::bad_alloc&) {
            return fail(error, "out of memory reading FSB5 sample headers");
        }
        if (!read_bank(have, head.data() + have, need - have))
            return fail(error, "cannot read FSB5 sample headers");
        if (!parse_fsb5_all(head.data(), head.size(), loc.size, out, error)) return false;
    }
    if (loc_out) *loc_out = loc;
    return true;
}

bool resolve_bank_path(const std::string& raw_path, const std::string& streaming_assets_dir,
                       const std::string& data_dir, std::vector<std::string>& candidates_out, std::string* error) {
    candidates_out.clear();
    ParsedPath parsed;
    if (!parse_path(raw_path, false, parsed, error)) return false;

    std::vector<ParsedPath> roots;
    auto add_root = [&](const std::string& dir) {
        if (dir.empty()) return;
        ParsedPath rp;
        if (parse_path(dir, true, rp, nullptr)) roots.push_back(std::move(rp));
    };
    add_root(streaming_assets_dir);
    add_root(data_dir);
    if (roots.empty()) return fail(error, "no allowed bank directories configured");

    if (parsed.absolute) {
        for (const ParsedPath& r : roots) {
            if (path_within_root(parsed, r)) {
                candidates_out.push_back(parsed.join());
                return true;
            }
        }
        return fail(error, "bank path is outside allowed game data directories");
    }

    const std::string rel = parsed.join();
    for (const ParsedPath& r : roots) {
        std::string full = r.join();
        if (!full.empty() && full.back() != '/' && full.back() != ':') full += '/';
        full += rel;
        if (std::find(candidates_out.begin(), candidates_out.end(), full) == candidates_out.end())
            candidates_out.push_back(std::move(full));
    }
    return !candidates_out.empty();
}

bool bank_path_relative(const std::string& raw_path, const std::string& root_dir, std::string& rel_out) {
    rel_out.clear();
    ParsedPath path, root;
    if (!parse_path(raw_path, false, path, nullptr) || !parse_path(root_dir, true, root, nullptr)) return false;
    if (!path_within_root(path, root)) return false;
    for (size_t i = root.segments.size(); i < path.segments.size(); i++) {
        if (!rel_out.empty()) rel_out += '/';
        rel_out += path.segments[i];
    }
    return !rel_out.empty();
}

}  // namespace radical::audio
