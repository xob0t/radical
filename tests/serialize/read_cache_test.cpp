// Unit tests for SerializedFile::read_range() / read_object() small reads through the shared block cache
// (serialize/block_cache.h):
// - out-of-order small object reads read each 4 KiB block once, and hit the cache after;
// - reads that hop between distant regions of a file (a prefab's classes) don't reread what they read;
// - a sequential scan reads ahead, in few reads;
// - large reads bypass the cache without evicting cached small objects;
// - a closing file's blocks are dropped;
// - zero-length and out-of-range reads behave safely.
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "serialize/block_cache.h"
#include "serialize/io.h"
#include "serialize/serialized_file.h"

using namespace radical::serialize;

namespace {

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what);
    }
}

class CountingFile : public IFile {
public:
    CountingFile(std::vector<uint8_t> data, size_t* reads, size_t* bytes = nullptr)
        : data_(std::move(data)), reads_(reads), bytes_(bytes) {}
    uint64_t size() const override { return data_.size(); }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (reads_) (*reads_)++;
        if (bytes_) *bytes_ += len;
        if (offset > data_.size() || len > data_.size() - offset) return false;
        if (len) std::memcpy(dst, data_.data() + offset, len);
        return true;
    }

private:
    std::vector<uint8_t> data_;
    size_t* reads_ = nullptr;
    size_t* bytes_ = nullptr;
};

void push_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}

void push_le32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 24));
}

void push_le64(std::vector<uint8_t>& v, uint64_t x) {
    push_le32(v, uint32_t(x));
    push_le32(v, uint32_t(x >> 32));
}

// Builds a minimal valid format-17 SerializedFile with `count` small objects plus one large payload at the end.
// After every `region` small objects comes a gap of `gap` bytes (0: none).
std::vector<uint8_t> build_synthetic_file(size_t small_count, size_t small_size, size_t large_size,
                                          std::vector<uint64_t>& offsets, size_t region = 0, size_t gap = 0) {
    std::vector<uint8_t> meta;
    // Unity version string "6000.0.60f1\0"
    const char* ver = "6000.0.60f1";
    meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
    push_le32(meta, 5);   // platform
    meta.push_back(0);    // enable_type_tree = false
    push_le32(meta, 1);   // 1 type
    push_le32(meta, 83);  // class_id = AudioClip
    meta.push_back(0);    // stripped
    meta.push_back(0xFF);
    meta.push_back(0xFF);  // script_type_index = -1
    for (int i = 0; i < 16; i++) meta.push_back(0);  // old_type_hash

    // Object table: small_count small objects + 1 large object
    const uint32_t total_objs = uint32_t(small_count + 1);
    push_le32(meta, total_objs);
    while (meta.size() % 4) meta.push_back(0);  // align(4) before objects (format >= 14)

    uint32_t rel_off = 0;
    offsets.clear();
    for (size_t i = 0; i < small_count; i++) {
        push_le64(meta, int64_t(i + 1));  // path_id
        push_le32(meta, rel_off);         // byte_start (relative to data_offset)
        push_le32(meta, uint32_t(small_size));
        push_le32(meta, 0);  // type_index
        offsets.push_back(rel_off);
        rel_off += uint32_t(small_size);
        if (region && (i + 1) % region == 0) rel_off += uint32_t(gap);
    }
    push_le64(meta, int64_t(small_count + 1));
    push_le32(meta, rel_off);
    push_le32(meta, uint32_t(large_size));
    push_le32(meta, 0);
    offsets.push_back(rel_off);
    const uint32_t payload_size = rel_off + uint32_t(large_size);

    push_le32(meta, 0);  // scripts
    push_le32(meta, 0);  // externals
    meta.push_back(0);   // user_info ""

    const uint32_t header_size = 20;
    const uint32_t data_offset = (header_size + uint32_t(meta.size()) + 15u) & ~15u;
    const uint32_t file_size = data_offset + payload_size;

    std::vector<uint8_t> file;
    file.reserve(file_size);
    push_be32(file, uint32_t(meta.size()));
    push_be32(file, file_size);
    push_be32(file, 17);  // format 17
    push_be32(file, data_offset);
    file.push_back(0);  // little-endian
    file.push_back(0);
    file.push_back(0);
    file.push_back(0);
    file.insert(file.end(), meta.begin(), meta.end());
    file.resize(data_offset, 0);
    for (size_t i = 0; i < payload_size; i++) file.push_back(uint8_t((i * 131 + 17) & 0xFF));
    for (uint64_t& o : offsets) o += data_offset;
    return file;
}

bool same(const std::vector<uint8_t>& buf, const std::vector<uint8_t>& bytes, uint64_t offset, size_t n) {
    return buf.size() == n && std::memcmp(buf.data(), bytes.data() + offset, n) == 0;
}

// Out-of-order small reads, the large-read bypass, and the edge cases.
void random_and_large() {
    const size_t kSmallCount = 500;
    const size_t kSmallSize = 200;        // 100 KiB in all: 25 blocks
    const size_t kLargeSize = 64 * 1024;  // > 32 KiB bypass threshold
    std::vector<uint64_t> offsets;
    std::vector<uint8_t> bytes = build_synthetic_file(kSmallCount, kSmallSize, kLargeSize, offsets);

    size_t reads = 0;
    std::string err;
    auto sf = SerializedFile::open(std::make_unique<CountingFile>(bytes, &reads), "synthetic.assets", nullptr, &err);
    expect(sf != nullptr, ("open synthetic SerializedFile: " + err).c_str());
    if (!sf) return;

    reads = 0;  // after the header and metadata
    std::vector<uint8_t> buf;
    bool all_match = true;
    // Non-monotonic order (backwards and interleaved) across the 100 KiB span.
    for (size_t step = 0; step < kSmallCount; step++) {
        const size_t idx = (step * 73) % kSmallCount;
        const ObjectInfo* oi = sf->find(int64_t(idx + 1));
        if (!oi || !sf->read_object(*oi, buf) || !same(buf, bytes, offsets[idx], kSmallSize)) {
            all_match = false;
            break;
        }
    }
    expect(all_match, "all 500 out-of-order small object reads returned exact bytes");
    const size_t blocks =
        (offsets[kSmallCount - 1] + kSmallSize - 1) / BlockCache::kBlock - offsets[0] / BlockCache::kBlock + 1;
    expect(reads <= blocks, "out-of-order small reads read each 4 KiB block at most once");
    const size_t after_first = reads;
    for (size_t idx = 0; idx < kSmallCount; idx++) {
        const ObjectInfo* oi = sf->find(int64_t(idx + 1));
        all_match = all_match && oi && sf->read_object(*oi, buf) && same(buf, bytes, offsets[idx], kSmallSize);
    }
    expect(all_match && reads == after_first, "reading them all again takes no read");

    const ObjectInfo* big = sf->find(int64_t(kSmallCount + 1));
    expect(big && sf->read_object(*big, buf) && same(buf, bytes, offsets[kSmallCount], kLargeSize),
           "large object read bypasses cache and returns exact bytes");
    expect(reads == after_first + 1, "large object performed 1 direct IFile::read");
    const ObjectInfo* first = sf->find(1);
    expect(first && sf->read_object(*first, buf) && same(buf, bytes, offsets[0], kSmallSize),
           "small object read after large read still hits cache");
    expect(reads == after_first + 1, "large read did not evict small-object blocks");

    uint8_t dummy = 0;
    expect(sf->read_range(bytes.size(), &dummy, 0), "zero-length read at EOF succeeds");
    expect(!sf->read_range(bytes.size() + 1, &dummy, 0), "zero-length read past EOF fails");
    expect(!sf->read_range(bytes.size() - 4, &dummy, 8), "out-of-bounds read fails");
    uint8_t tail[8];
    expect(sf->read_range(bytes.size() - 8, tail, 8) && std::memcmp(tail, bytes.data() + bytes.size() - 8, 8) == 0,
           "a read of the file's last, partial block");

    // Compact index checks: sorted file keeps 16 B/object with no auxiliary index; missing path_ids return null.
    expect(sizeof(ObjectInfo) == 16, "ObjectInfo is 16 bytes");
    expect(sf->find(0) == nullptr && sf->find(int64_t(kSmallCount + 2)) == nullptr, "missing path_ids return nullptr");
    expect(sf->memory_stats().index.requested == sf->objects().capacity() * 16, "sorted file has no auxiliary index");

    // Unsorted path_ids (with negative 64-bit ids) and an object exceeding the 20-bit inline size (>= 1 MiB).
    {
        const size_t kHugeSize = (1u << 20) + 123;
        std::vector<int64_t> ids = {500, -9000000000000LL, 42, 1000000000000LL, 7};
        std::vector<uint32_t> sizes = {16, 32, uint32_t(kHugeSize), 24, 64};
        std::vector<uint8_t> meta;
        const char* ver = "6000.0.60f1";
        meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
        push_le32(meta, 5);
        meta.push_back(0);
        push_le32(meta, 1);
        push_le32(meta, 49);  // TextAsset
        meta.push_back(0);
        meta.push_back(0xFF);
        meta.push_back(0xFF);
        for (int i = 0; i < 16; i++) meta.push_back(0);
        push_le32(meta, uint32_t(ids.size()));
        while (meta.size() % 4) meta.push_back(0);
        uint32_t rel = 0;
        std::vector<uint32_t> rels;
        for (size_t i = 0; i < ids.size(); i++) {
            push_le64(meta, uint64_t(ids[i]));
            push_le32(meta, rel);
            push_le32(meta, sizes[i]);
            push_le32(meta, 0);
            rels.push_back(rel);
            rel += sizes[i];
        }
        push_le32(meta, 0);
        push_le32(meta, 0);
        meta.push_back(0);
        const uint32_t data_off = (20 + uint32_t(meta.size()) + 15u) & ~15u;
        std::vector<uint8_t> ufile;
        ufile.reserve(data_off + rel);
        push_be32(ufile, uint32_t(meta.size()));
        push_be32(ufile, data_off + rel);
        push_be32(ufile, 17);
        push_be32(ufile, data_off);
        ufile.insert(ufile.end(), 4, 0);
        ufile.insert(ufile.end(), meta.begin(), meta.end());
        ufile.resize(data_off, 0);
        for (size_t i = 0; i < rel; i++) ufile.push_back(uint8_t((i * 29 + 7) & 0xFF));
        std::string uerr;
        auto usf = SerializedFile::open(std::make_unique<CountingFile>(ufile, nullptr), "unsorted.assets", nullptr, &uerr);
        expect(usf != nullptr, ("open unsorted SerializedFile: " + uerr).c_str());
        if (usf) {
            bool order_ok = usf->objects().size() == ids.size();
            for (size_t i = 0; order_ok && i < ids.size(); i++) order_ok = usf->objects()[i].path_id == ids[i];
            expect(order_ok, "unsorted file preserves file order in objects()");
            bool lookup_ok = true;
            for (size_t i = 0; i < ids.size(); i++) {
                const ObjectInfo* oi = usf->find(ids[i]);
                if (!oi || usf->object_size(*oi) != sizes[i] || usf->object_offset(*oi) != data_off + rels[i] ||
                    usf->object_class_id(*oi) != 49 || !usf->read_object(*oi, buf) || buf.size() != sizes[i] ||
                    std::memcmp(buf.data(), ufile.data() + data_off + rels[i], sizes[i]) != 0) {
                    lookup_ok = false;
                    break;
                }
            }
            expect(lookup_ok, "unsorted lookup and >1 MiB overflow size read exact bytes");
            expect(usf->find(-1) == nullptr && usf->find(9999999999999LL) == nullptr, "unsorted missing ids return nullptr");
        }
    }

    // The shared block cache across many SerializedFiles: its memory stays fixed.
    {
        std::vector<std::unique_ptr<SerializedFile>> files;
        for (int i = 0; i < 8; i++) {
            std::string ferr;
            auto f = SerializedFile::open(std::make_unique<CountingFile>(bytes, nullptr),
                                          "multi" + std::to_string(i) + ".assets", nullptr, &ferr);
            expect(f != nullptr, "open multi file for shared cache bound check");
            if (f) {
                const ObjectInfo* oi = f->find(1);
                expect(oi && f->read_object(*oi, buf) && buf.size() == kSmallSize, "read from multi file");
                files.push_back(std::move(f));
            }
        }
        radical::HeapBytes shared_bytes;
        size_t active_slots = 0;
        SerializedFile::shared_read_cache_memory(shared_bytes, active_slots);
        expect(active_slots >= 8 && active_slots <= 9, "the block cache holds blocks of the 8 files read (and this one)");
        expect(shared_bytes.requested <= BlockCache::kBlock * 1024, "shared read cache memory stays within its 4 MiB");
    }

    const size_t held = BlockCache::shared().stats().blocks;
    sf.reset();
    expect(BlockCache::shared().stats().blocks < held, "a closing file's blocks are dropped");
}

// A prefab's load: one object from each of three distant regions in turn, each region read in order. A single
// window per file refilled for nearly every read; blocks read each region's bytes about once.
void interleaved_regions() {
    const size_t kRegion = 300, kSize = 200, kGap = 1 << 20;
    std::vector<uint64_t> offsets;
    std::vector<uint8_t> bytes = build_synthetic_file(3 * kRegion, kSize, 64, offsets, kRegion, kGap);
    size_t reads = 0, read_bytes = 0;
    std::string err;
    auto sf = SerializedFile::open(std::make_unique<CountingFile>(bytes, &reads, &read_bytes), "regions.assets",
                                   nullptr, &err);
    expect(sf != nullptr, ("open regions SerializedFile: " + err).c_str());
    if (!sf) return;
    reads = read_bytes = 0;
    std::vector<uint8_t> buf;
    bool ok = true;
    for (size_t i = 0; i < kRegion; i++)
        for (size_t r = 0; r < 3; r++) {
            const size_t idx = r * kRegion + i;
            const ObjectInfo* oi = sf->find(int64_t(idx + 1));
            ok = ok && oi && sf->read_object(*oi, buf) && same(buf, bytes, offsets[idx], kSize);
        }
    expect(ok, "interleaved reads return exact bytes");
    const size_t data = 3 * kRegion * kSize;  // 176 KiB
    expect(read_bytes <= 2 * data + 3 * BlockCache::kBlock, "interleaved regions read about their own bytes once");
    expect(reads <= 3 * (kRegion * kSize / BlockCache::kBlock + 2), "and about one read per block");
}

// A scan in file order reads ahead: few reads for many blocks.
void sequential_scan() {
    const size_t kCount = 2000, kSize = 200;  // 400 KiB: 98 blocks
    std::vector<uint64_t> offsets;
    std::vector<uint8_t> bytes = build_synthetic_file(kCount, kSize, 64, offsets);
    size_t reads = 0, read_bytes = 0;
    std::string err;
    auto sf =
        SerializedFile::open(std::make_unique<CountingFile>(bytes, &reads, &read_bytes), "scan.assets", nullptr, &err);
    expect(sf != nullptr, ("open scan SerializedFile: " + err).c_str());
    if (!sf) return;
    reads = read_bytes = 0;
    std::vector<uint8_t> buf;
    bool ok = true;
    for (size_t idx = 0; idx < kCount; idx++) {
        const ObjectInfo* oi = sf->find(int64_t(idx + 1));
        ok = ok && oi && sf->read_object(*oi, buf) && same(buf, bytes, offsets[idx], kSize);
    }
    expect(ok, "a sequential scan returns exact bytes");
    expect(reads <= 10, "a sequential scan reads ahead (at most 10 reads for 98 blocks)");
    expect(read_bytes <= kCount * kSize + BlockCache::kMaxRun * BlockCache::kBlock, "and reads little past its end");
}

// ScopedPreload buffers the file's data region in one sequential read, supports nesting,
// falls back when max_bytes is smaller than the data span, and releases the buffer on exit.
void scoped_preload() {
    const size_t kCount = 500, kSize = 200, kLarge = 48 * 1024;
    std::vector<uint64_t> offsets;
    std::vector<uint8_t> bytes = build_synthetic_file(kCount, kSize, kLarge, offsets, 50, 8192);
    size_t reads = 0, read_bytes = 0;
    std::string err;
    auto sf = SerializedFile::open(std::make_unique<CountingFile>(bytes, &reads, &read_bytes), "preload.assets",
                                   nullptr, &err);
    expect(sf != nullptr, ("open preload SerializedFile: " + err).c_str());
    if (!sf) return;

    const size_t data_span = static_cast<size_t>(sf->file_size() - sf->data_offset());
    std::vector<uint8_t> buf;

    // 1. Active preload serves out-of-order small reads and large reads from one IFile::read.
    reads = read_bytes = 0;
    {
        SerializedFile::ScopedPreload preload(*sf);
        expect(preload.active(), "ScopedPreload activates for file within limit");
        expect(reads == 1 && read_bytes == data_span, "ScopedPreload performs exactly one sequential data-region read");
        bool ok = true;
        for (size_t step = 0; step < kCount; step++) {
            const size_t idx = (step * 73) % kCount;
            const ObjectInfo* oi = sf->find(int64_t(idx + 1));
            ok = ok && oi && sf->read_object(*oi, buf) && same(buf, bytes, offsets[idx], kSize);
        }
        const ObjectInfo* big = sf->find(int64_t(kCount + 1));
        ok = ok && big && sf->read_object(*big, buf) && same(buf, bytes, offsets[kCount], kLarge);
        expect(ok && reads == 1, "all out-of-order small and large reads hit the preload buffer with zero extra I/O");

        // Nested scope does not re-read or release early.
        {
            SerializedFile::ScopedPreload nested(*sf);
            expect(nested.active() && reads == 1, "nested ScopedPreload reuses existing buffer");
        }
        const ObjectInfo* first = sf->find(1);
        expect(first && sf->read_object(*first, buf) && same(buf, bytes, offsets[0], kSize) && reads == 1,
               "outer ScopedPreload stays active after nested scope exits");
    }

    // 2. After scope exit, the buffer is released and reads go back through the file / block cache.
    reads = read_bytes = 0;
    const ObjectInfo* big = sf->find(int64_t(kCount + 1));
    expect(big && sf->read_object(*big, buf) && same(buf, bytes, offsets[kCount], kLarge) && reads == 1,
           "reads hit underlying file again after ScopedPreload exits");

    // 3. Cap smaller than data span falls back cleanly without error.
    reads = read_bytes = 0;
    {
        SerializedFile::ScopedPreload capped(*sf, data_span - 1);
        expect(!capped.active() && reads == 0, "ScopedPreload skips buffering when data span exceeds max_bytes");
        const ObjectInfo* oi = sf->find(1);
        expect(oi && sf->read_object(*oi, buf) && same(buf, bytes, offsets[0], kSize) && reads >= 1,
               "fallback path still reads exact bytes through BlockCache");
    }
}

}  // namespace

int main() {
    random_and_large();
    interleaved_regions();
    sequential_scan();
    scoped_preload();
    std::printf("serialize read cache: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
