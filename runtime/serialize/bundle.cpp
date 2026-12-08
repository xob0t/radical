#include "serialize/bundle.h"

#include <cstring>

namespace radical::serialize {

namespace {

enum : uint32_t {
    kCompressionMask = 0x3F,
    kBlocksInfoAtEnd = 0x80,
    kPaddingAtStart = 0x200,
};

bool fail(std::string* error, const char* msg) {
    if (error) *error = msg;
    return false;
}

bool decompress(uint32_t method, const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len, std::string* error) {
    switch (method) {
    case 0:
        if (src_len != dst_len) return fail(error, "uncompressed block size mismatch");
        std::memcpy(dst, src, dst_len);
        return true;
    case 2:
    case 3:
        if (lz4_decompress(src, src_len, dst, dst_len) != static_cast<long>(dst_len)) return fail(error, "bad LZ4 block");
        return true;
    case 1: return fail(error, "LZMA-compressed bundles are not supported yet");
    default: return fail(error, "unknown bundle compression");
    }
}

class EntryFile : public IFile {
public:
    EntryFile(Bundle& b, uint64_t offset, uint64_t size) : b_(b), offset_(offset), size_(size) {}
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        return b_.read_stream(offset_ + offset, dst, len);
    }

private:
    Bundle& b_;
    uint64_t offset_, size_;
};

}  // namespace

long lz4_decompress(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) {
    size_t ip = 0, op = 0;
    while (ip < src_len) {
        uint8_t token = src[ip++];
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do {
                if (ip >= src_len) return -1;
                b = src[ip++];
                lit += b;
            } while (b == 255);
        }
        if (lit > src_len - ip || lit > dst_len - op) return -1;
        std::memcpy(dst + op, src + ip, lit);
        ip += lit;
        op += lit;
        if (ip >= src_len) break;  // the last sequence has literals only
        if (src_len - ip < 2) return -1;
        size_t off = static_cast<size_t>(src[ip]) | static_cast<size_t>(src[ip + 1]) << 8;
        ip += 2;
        if (off == 0 || off > op) return -1;
        size_t match = (token & 15) + 4;
        if ((token & 15) == 15) {
            uint8_t b;
            do {
                if (ip >= src_len) return -1;
                b = src[ip++];
                match += b;
            } while (b == 255);
        }
        if (match > dst_len - op) return -1;
        for (size_t k = 0; k < match; ++k, ++op) dst[op] = dst[op - off];  // overlapping copy
    }
    return static_cast<long>(op);
}

long lz4_decompress_partial(const uint8_t* src, size_t src_len, uint8_t* dst, size_t target_len) {
    if (target_len == 0) return 0;
    size_t ip = 0, op = 0;
    while (ip < src_len && op < target_len) {
        uint8_t token = src[ip++];
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do {
                if (ip >= src_len) return -1;
                b = src[ip++];
                lit += b;
            } while (b == 255);
        }
        if (lit > src_len - ip) return -1;
        const size_t lit_take = lit < (target_len - op) ? lit : (target_len - op);
        std::memcpy(dst + op, src + ip, lit_take);
        ip += lit;
        op += lit_take;
        if (op >= target_len || ip >= src_len) break;
        if (src_len - ip < 2) return -1;
        size_t off = static_cast<size_t>(src[ip]) | static_cast<size_t>(src[ip + 1]) << 8;
        ip += 2;
        if (off == 0 || off > op) return -1;
        size_t match = (token & 15) + 4;
        if ((token & 15) == 15) {
            uint8_t b;
            do {
                if (ip >= src_len) return -1;
                b = src[ip++];
                match += b;
            } while (b == 255);
        }
        const size_t match_take = match < (target_len - op) ? match : (target_len - op);
        for (size_t k = 0; k < match_take; ++k, ++op) dst[op] = dst[op - off];  // overlapping copy
    }
    return static_cast<long>(op);
}

bool Bundle::is_bundle(IFile& file) {
    char sig[8];
    return file.size() >= 8 && file.read(0, sig, 8) && std::memcmp(sig, "UnityFS", 8) == 0;
}

std::unique_ptr<Bundle> Bundle::open(std::shared_ptr<IFile> file, std::string* error) {
    std::unique_ptr<Bundle> b(new Bundle());
    b->file_ = std::move(file);
    IFile& f = *b->file_;
    uint8_t head[512];
    size_t head_len = f.size() < sizeof head ? static_cast<size_t>(f.size()) : sizeof head;
    if (!f.read(0, head, head_len)) { fail(error, "read failed"); return nullptr; }
    ByteReader r(head, head_len, true);
    std::string sig;
    r.cstr(sig);
    if (sig != "UnityFS") { fail(error, "not a UnityFS bundle"); return nullptr; }
    b->format_ = r.u32();
    r.cstr(b->engine_version_);
    r.cstr(b->revision_);
    uint64_t total = r.u64();
    uint32_t info_compressed = r.u32();
    uint32_t info_size = r.u32();
    uint32_t flags = r.u32();
    if (!r.ok()) { fail(error, "truncated bundle header"); return nullptr; }
    if (total > f.size()) { fail(error, "bundle size exceeds file"); return nullptr; }
    if (b->format_ >= 7) r.align(16);
    if (info_compressed > f.size() || info_size > (64u << 20)) { fail(error, "blocks info out of range"); return nullptr; }
    uint64_t info_at = (flags & kBlocksInfoAtEnd) ? f.size() - info_compressed : r.pos();
    if (info_at > f.size() || info_compressed > f.size() - info_at) { fail(error, "blocks info out of range"); return nullptr; }

    std::vector<uint8_t> packed(info_compressed), info(info_size);
    if (!f.read(info_at, packed.data(), packed.size())) { fail(error, "blocks info read failed"); return nullptr; }
    if (!decompress(flags & kCompressionMask, packed.data(), packed.size(), info.data(), info.size(), error)) return nullptr;

    uint64_t data_at = (flags & kBlocksInfoAtEnd) ? r.pos() : info_at + info_compressed;
    if (flags & kPaddingAtStart) data_at = (data_at + 15) & ~uint64_t(15);

    ByteReader ir(info.data(), info.size(), true);
    ir.skip(16);  // hash
    int32_t nblocks = ir.i32();
    if (!ir.ok() || nblocks < 0 || static_cast<size_t>(nblocks) > ir.remaining() / 10) { fail(error, "bad block count"); return nullptr; }
    uint64_t file_off = data_at, stream_off = 0;
    for (int32_t i = 0; i < nblocks; ++i) {
        Block blk;
        blk.uncompressed_size = ir.u32();
        blk.compressed_size = ir.u32();
        blk.flags = ir.u16();
        blk.file_offset = file_off;
        blk.stream_offset = stream_off;
        file_off += blk.compressed_size;
        stream_off += blk.uncompressed_size;
        b->blocks_.push_back(blk);
    }
    if (file_off > f.size()) { fail(error, "blocks run past end of file"); return nullptr; }
    int32_t nentries = ir.i32();
    if (!ir.ok() || nentries < 0 || static_cast<size_t>(nentries) > ir.remaining() / 21) { fail(error, "bad entry count"); return nullptr; }
    for (int32_t i = 0; i < nentries; ++i) {
        Entry e;
        e.offset = ir.u64();
        e.size = ir.u64();
        e.flags = ir.u32();
        ir.cstr(e.path);
        if (e.offset > stream_off || e.size > stream_off - e.offset) { fail(error, "entry out of range"); return nullptr; }
        b->entries_.push_back(e);
    }
    if (!ir.ok()) { fail(error, "truncated blocks info"); return nullptr; }
    return b;
}

bool Bundle::load_block(size_t index) {
    if (index == cached_block_) return true;
    const Block& blk = blocks_[index];
    std::vector<uint8_t> packed(blk.compressed_size);
    if (!file_->read(blk.file_offset, packed.data(), packed.size())) return false;
    cache_.resize(blk.uncompressed_size);
    if (!decompress(blk.flags & kCompressionMask, packed.data(), packed.size(), cache_.data(), cache_.size(), nullptr)) {
        cached_block_ = SIZE_MAX;
        return false;
    }
    cached_block_ = index;
    return true;
}

bool Bundle::read_stream(uint64_t offset, void* dst, size_t len) {
    uint8_t* out = static_cast<uint8_t*>(dst);
    // Blocks are few (128 KB each for LZ4 bundles); a binary search keeps big bundles cheap.
    size_t lo = 0, hi = blocks_.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (blocks_[mid].stream_offset + blocks_[mid].uncompressed_size <= offset) lo = mid + 1;
        else hi = mid;
    }
    for (size_t i = lo; len > 0; ++i) {
        if (i >= blocks_.size() || !load_block(i)) return false;
        const Block& blk = blocks_[i];
        uint64_t in = offset - blk.stream_offset;
        size_t n = static_cast<size_t>(blk.uncompressed_size - in);
        if (n > len) n = len;
        std::memcpy(out, cache_.data() + in, n);
        out += n;
        offset += n;
        len -= n;
    }
    return true;
}

std::unique_ptr<IFile> Bundle::open_entry(const Entry& e) {
    return std::unique_ptr<IFile>(new EntryFile(*this, e.offset, e.size));
}

}  // namespace radical::serialize
