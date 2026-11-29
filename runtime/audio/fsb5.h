// FSB5 sound banks, as Unity 5+ stores AudioClip data (one bank per clip, usually one sound).
//
// The layout follows the format as vgmstream documents it (fsb5.c): a 0x3c-byte header
// (0x40 in version 0), one 64-bit packed header per sound followed by optional extra chunks,
// an optional name table, then the sound data. Portable code: no platform APIs.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::audio {

enum class Codec : uint32_t {
    None = 0,
    PCM8 = 1,
    PCM16 = 2,
    PCM24 = 3,
    PCM32 = 4,
    PCMFloat = 5,
    GCADPCM = 6,
    IMAADPCM = 7,
    VAG = 8,
    HEVAG = 9,
    XMA = 10,
    MPEG = 11,
    CELT = 12,
    AT9 = 13,
    XWMA = 14,
    Vorbis = 15,
    FADPCM = 16,
    Opus = 17,
};
const char* codec_name(Codec c);

// The most channels a sound may have: banks with more are rejected (the mixer reads at most
// this many per frame).
constexpr int kMaxChannels = 8;

struct VorbisSeekEntry {
    uint32_t sample;  // first sample the decoder outputs after restarting at `offset`
    uint32_t offset;  // byte offset of a packet's size field, from the start of the sound's data
};

struct Fsb5Sound {
    Codec codec = Codec::None;
    int channels = 0;
    int rate = 0;
    int64_t samples = 0;       // sample frames
    uint64_t data_offset = 0;  // from the start of the bank
    uint64_t data_size = 0;
    bool has_loop = false;
    int64_t loop_start = 0;  // frames; loop_end is exclusive
    int64_t loop_end = 0;
    // Vorbis: CRC-32 of the setup header the stream was encoded with (the bank leaves the
    // headers out), and the seek table.
    uint32_t vorbis_crc = 0;
    std::vector<VorbisSeekEntry> vorbis_seek;
};

// Bytes of the bank's start a parse needs: call with at least kFsb5MinHeader bytes, and if it
// returns false with *need set larger than what was given, call again with that many.
constexpr size_t kFsb5MinHeader = 0x40;

// Parses the first sound of a bank. `size` is how many bytes of the bank `data` holds (the
// header part is enough); bank_size is the whole bank's size, for the data range check.
bool parse_fsb5(const uint8_t* data, size_t size, uint64_t bank_size, Fsb5Sound& out, std::string* error,
                size_t* need = nullptr);

}  // namespace radical::audio
