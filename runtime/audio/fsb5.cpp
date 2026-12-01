#include "audio/fsb5.h"

#include <cstdint>
#include <cstring>

namespace radical::audio {

namespace {

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | uint64_t(le32(p + 4)) << 32; }

bool fail(std::string* error, const char* what) {
    if (error) *error = what;
    return false;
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
    // At least one whole sample record (its 8-byte packed header; extra chunks are checked as read).
    if (sample_headers < 8) return fail(error, "FSB5 sample headers too short for one sound");
    const uint64_t header_end = base + uint64_t(sample_headers);
    if (bank_size && header_end > bank_size) return fail(error, "FSB5 sample headers past the bank");
    if (header_end > size) {
        if (need && header_end <= SIZE_MAX) *need = size_t(header_end);
        return fail(error, "short FSB5 sample headers");
    }
    const uint64_t data_start = header_end + uint64_t(name_table);

    const uint8_t* h = d + base;
    const uint64_t packed = le64(h);
    bool next = packed & 1;
    static const int kRates[] = {4000, 8000, 11000, 11025, 16000, 22050, 24000, 32000, 44100, 48000, 96000};
    const uint32_t rate_index = uint32_t(packed >> 1) & 0xf;
    out.rate = rate_index < sizeof(kRates) / sizeof(kRates[0]) ? kRates[rate_index] : 0;
    static const int kChannels[] = {1, 2, 6, 8};
    out.channels = kChannels[(packed >> 5) & 3];
    const uint64_t offset = ((packed >> 7) & 0x7ffffffu) * 32;
    out.samples = int64_t(packed >> 34);
    out.codec = Codec(mode);

    // Extra chunks: 32-bit header (bit 0 more follow, bits 1..24 size, 25..31 type), then data.
    uint64_t e = base + 8;
    while (next) {
        if (e + 4 > header_end) return fail(error, "FSB5 extra chunk past the sample headers");
        const uint32_t c = le32(d + e);
        next = c & 1;
        const uint32_t csize = (c >> 1) & 0xffffff;
        const uint32_t type = (c >> 25) & 0x7f;
        const uint8_t* body = d + e + 4;
        if (e + 4 + uint64_t(csize) > header_end) return fail(error, "FSB5 extra chunk too long");
        switch (type) {
            case 1:  // channels
                if (csize >= 1) out.channels = body[0];
                break;
            case 2:  // sample rate
                if (csize >= 4) out.rate = int(le32(body));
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
            default: break;
        }
        e += 4 + uint64_t(csize);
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
    if (bank_size && data_start + data_size > bank_size) return fail(error, "FSB5 data section past the bank");
    if (out.channels <= 0 || out.rate <= 0) return fail(error, "FSB5 sound without channels or rate");
    if (out.channels > kMaxChannels) return fail(error, "FSB5 sound has more than 8 channels");
    if (out.samples < 0) return fail(error, "FSB5 sound with a negative length");
    // Seek points past the sound's data are useless; drop them so a seek never starts there.
    while (!out.vorbis_seek.empty() && out.vorbis_seek.back().offset >= out.data_size) out.vorbis_seek.pop_back();
    return true;
}

}  // namespace radical::audio
