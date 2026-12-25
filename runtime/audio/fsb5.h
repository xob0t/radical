// FSB5 sound banks, as Unity 5+ (one bank per clip) and FMOD Studio .bank RIFF containers
// (multi-subsound banks inside a top-level "SND " chunk) store audio data.
//
// The layout follows the format as vgmstream documents it (fsb5.c): a 0x3c-byte header
// (0x40 in version 0), one 64-bit packed header per sound followed by optional extra chunks,
// an optional name table, then the sound data. Portable code: no platform APIs.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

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
    // The `len` bytes at `offset` if they are in memory (all of a memory range, or a file range's read-ahead),
    // else null.
    virtual const uint8_t* view(uint64_t offset, size_t len) const {
        const uint8_t* d = data();
        return d && offset <= size() && len <= size() - offset ? d + offset : nullptr;
    }
    // Bytes from the start held in memory (view() shows any range inside them): all of a memory range, a file
    // range's read-ahead, else 0.
    virtual uint64_t memory_prefix() const { return data() ? size() : 0; }
};

// Optional FSB5 XOR+bit-reverse decrypting Bytes decorator: wraps `[base_offset, base_offset + size)` of an
// underlying Bytes source and decrypts reads in-place using `dst[j] = kBitRev[dst[j]] ^ key[(key_offset + offset + j) % key_len]`,
// supporting O(1) random-access seeking for streaming codecs without extra disk or memory copies.
class Fsb5DecryptBytes final : public Bytes {
public:
    Fsb5DecryptBytes(std::shared_ptr<Bytes> base, uint64_t base_offset, uint64_t size,
                     std::shared_ptr<const std::vector<uint8_t>> key, uint64_t key_offset = 0);
    Fsb5DecryptBytes(std::shared_ptr<Bytes> base, uint64_t base_offset, uint64_t size, std::string_view key,
                     uint64_t key_offset = 0);

    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override;
    bool in_memory() const override { return false; }

private:
    std::shared_ptr<Bytes> base_;
    uint64_t base_offset_ = 0;
    uint64_t size_ = 0;
    std::shared_ptr<const std::vector<uint8_t>> key_;
    uint64_t key_offset_ = 0;
};

// Sets or clears (when empty) the optional global FSB5 decryption key. Thread-safe; never logs the key.
// Returns true if the stored key bytes changed.
bool set_fsb5_decrypt_key(std::string_view key);
std::shared_ptr<const std::vector<uint8_t>> fsb5_decrypt_key();
uint64_t fsb5_decrypt_key_generation();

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
// Sample rate and header metadata bounds: prevent malformed banks from overflowing stream buffer
// calculations (especially on 32-bit Vita) or exhausting memory while reading sample headers.
constexpr int kMaxSampleRate = 384000;
constexpr uint32_t kMaxFsb5Sounds = 65536;
constexpr size_t kMaxFsb5HeaderBytes = 16 * 1024 * 1024;
constexpr uint32_t kMaxRiffChunks = 4096;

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

// Parsed header table of a multi-subsound FSB5 bank.
struct Fsb5Bank {
    uint32_t version = 0;
    Codec codec = Codec::None;
    uint64_t data_start = 0;  // offset of the sound data section from the start of the FSB5 bank
    uint64_t data_size = 0;   // declared byte size of the sound data section
    uint64_t total_size = 0;  // data_start + data_size
    std::vector<Fsb5Sound> sounds;
};

// Parses all subsound headers (`num_samples` entries) of an FSB5 bank. `size` is how many bytes
// of the bank `data` holds (the FSB5 header and sample_headers table are enough); `bank_size` is
// the whole bank's size (0 if unknown), for range validation. On truncated header input, returns
// false with `*need` set to the required prefix length.
bool parse_fsb5_all(const uint8_t* data, size_t size, uint64_t bank_size, Fsb5Bank& out, std::string* error,
                    size_t* need = nullptr);

// Byte range of an FSB5 bank inside a file (either a raw .fsb at offset 0, or a RIFF "FEV "
// container's top-level "SND " chunk).
struct Fsb5Location {
    uint64_t offset = 0;     // byte offset of the "FSB5" header inside the file
    uint64_t size = 0;       // bounded byte size of the FSB5 bank within the container/file
    bool encrypted = false;  // true when the FSB5 bank is XOR+bitrev encrypted
};

// Locates an FSB5 bank inside a raw .fsb file ("FSB5" at offset 0) or a RIFF "FEV " container
// ("SND " chunk, checking align_up(SND+8, 32) and SND+8). Checks plaintext "FSB5" first; if not
// plaintext and a decryption key is configured (or passed explicitly), checks the decrypted magic.
// Reads only small chunk headers via bounded random-access I/O, never loading the whole file.
bool locate_fsb5(Bytes& file, Fsb5Location& out, std::string* error);
bool locate_fsb5(Bytes& file, Fsb5Location& out, std::string_view key, std::string* error);

// Reads only the container chunk headers and the FSB5 header + sample-header table from `file`
// (never the audio payload) and parses all subsounds into `out`. Each sound's `data_offset` is
// relative to the FSB5 bank start (add `loc_out->offset` for the offset within `file`).
bool parse_fsb5_bank(Bytes& file, Fsb5Bank& out, std::string* error, Fsb5Location* loc_out = nullptr);
bool parse_fsb5_bank(Bytes& file, Fsb5Bank& out, std::string_view key, std::string* error,
                     Fsb5Location* loc_out = nullptr);

// Sandboxes and resolves a bank path (relative or absolute) against the allowed game data roots
// (`streaming_assets_dir` and `data_dir`). Rejects empty paths, control characters, "..", UNC
// paths, alternate data streams, and absolute paths outside the allowed roots. For relative
// paths, emits candidate paths under `streaming_assets_dir` first and then `data_dir`.
bool resolve_bank_path(const std::string& raw_path, const std::string& streaming_assets_dir,
                       const std::string& data_dir, std::vector<std::string>& candidates_out,
                       std::string* error = nullptr);

// A bank path's part under `root_dir` (forward slashes, no "." segments), lexically, as resolve_bank_path compares
// them: "Ghost.bank" for "<root_dir>\\Ghost.bank". False when `raw_path` isn't an absolute path under `root_dir`.
// The first-use trace names a bank by it, so a list made on one machine names the same bank on another.
bool bank_path_relative(const std::string& raw_path, const std::string& root_dir, std::string& rel_out);

}  // namespace radical::audio
