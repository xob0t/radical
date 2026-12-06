// Unit tests for SerializedFile::read_range() / read_object() small reads through the shared block cache
// (serialize/block_cache.h):
// - out-of-order small object reads read each 4 KiB block once, and hit the cache after;
// - reads that hop between distant regions of a file (a prefab's classes) don't reread what they read;
// - a sequential scan reads ahead, in few reads;
// - large reads bypass the cache without evicting cached small objects;
// - a closing file's blocks are dropped;
// - zero-length and out-of-range reads behave safely.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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
        const size_t expected_req = BlockCache::shared().arena_bytes() + BlockCache::shared().scratch_bytes();
        expect(shared_bytes.requested == expected_req, "shared read cache memory accounts for arena plus scratch buffer");
        expect(shared_bytes.requested <= BlockCache::kBlock * (BlockCache::kDefaultBlocks + BlockCache::kMaxRun),
               "shared read cache memory stays within its arena + scratch bound");
    }

    const size_t held = BlockCache::shared().stats().blocks;
    sf.reset();
    expect(BlockCache::shared().stats().blocks < held, "a closing file's blocks are dropped");
}

// A prefab's load: one object from each of three distant regions in turn, each region read in order. Multi-stream
// read-ahead doubles each region's run independently so 3 x 98 blocks take few reads in all.
void interleaved_regions() {
    const size_t kRegion = 2000, kSize = 200, kGap = 1 << 20;  // 3 x 400 KiB = 3 x 98 blocks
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
    const size_t data = 3 * kRegion * kSize;
    expect(read_bytes <= data + 3 * BlockCache::kMaxRun * BlockCache::kBlock,
           "interleaved regions read little past their ends");
    expect(reads <= 30, "multi-stream read-ahead keeps 3 x 98 interleaved blocks to at most 30 reads");
}

// Non-sequential reference-order reads within a dense band cluster into aligned reads when the cache has room.
void dense_band_clustering() {
    const size_t kBlocks = 256;  // 1 MiB band
    std::vector<uint8_t> raw(kBlocks * BlockCache::kBlock);
    for (size_t i = 0; i < raw.size(); i++) raw[i] = uint8_t((i * 37 + 11) & 0xFF);
    size_t reads = 0, read_bytes = 0;
    CountingFile file(raw, &reads, &read_bytes);
    BlockCache cache(4096);  // 16 MiB startup budget -> 64 KiB clusters
    BlockCache::ReadAhead ra;
    std::mutex io;
    bool ok = true;
    uint8_t tmp[64];
    for (size_t step = 0; step < kBlocks; step++) {
        const size_t blk = (step * 73) % kBlocks;
        const uint64_t off = uint64_t(blk) * BlockCache::kBlock + 128;
        ok = ok && cache.read(1, file, raw.size(), off, tmp, sizeof tmp, ra, io) &&
             std::memcmp(tmp, raw.data() + off, sizeof tmp) == 0;
    }
    expect(ok, "dense band non-sequential reads return exact bytes");
    expect(reads <= 24, "dense band clustering cuts 256 random-order blocks to <= 24 reads");
    expect(read_bytes <= raw.size() + BlockCache::kBlock, "dense band clustering does not re-read cached blocks");
}

// Two (or more) threads missing on the same block re-check the map after acquiring `io` so the block is read once.
void concurrent_dedup() {
    std::vector<uint8_t> raw(16 * BlockCache::kBlock);
    for (size_t i = 0; i < raw.size(); i++) raw[i] = uint8_t((i * 53 + 7) & 0xFF);

    class SlowFile : public IFile {
    public:
        SlowFile(const std::vector<uint8_t>& d, std::atomic<size_t>& r) : data_(d), reads_(r) {}
        uint64_t size() const override { return data_.size(); }
        bool read(uint64_t offset, void* dst, size_t len) override {
            reads_.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            if (offset > data_.size() || len > data_.size() - offset) return false;
            std::memcpy(dst, data_.data() + offset, len);
            return true;
        }
    private:
        const std::vector<uint8_t>& data_;
        std::atomic<size_t>& reads_;
    };

    std::atomic<size_t> reads{0};
    SlowFile file(raw, reads);
    BlockCache cache(64);
    BlockCache::ReadAhead ra;
    std::mutex io;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<bool> all_ok{true};
    constexpr int kThreads = 4;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; t++) {
        threads.emplace_back([&, t] {
            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            uint8_t buf[256];
            const uint64_t off = 3 * BlockCache::kBlock + uint64_t(t) * 64;
            if (!cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io) ||
                std::memcmp(buf, raw.data() + off, sizeof buf) != 0)
                all_ok.store(false);
        });
    }
    while (ready.load() < kThreads) std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto& th : threads) th.join();
    const BlockCache::Stats st = cache.stats();
    expect(all_ok.load(), "concurrent readers on the same block all got exact bytes");
    expect(reads.load() == 1 && st.misses == 1 && st.hits == kThreads - 1,
           "re-checking the block map under the io lock reads a contested block once");
}

// Shrinking the cache keeps the most recently used blocks, drops the surplus arena, and frees the scratch buffer.
void shrink_and_scratch() {
    const size_t kBlocks = 64;
    std::vector<uint8_t> raw(kBlocks * BlockCache::kBlock);
    for (size_t i = 0; i < raw.size(); i++) raw[i] = uint8_t((i * 19 + 3) & 0xFF);
    size_t reads = 0;
    CountingFile file(raw, &reads);
    BlockCache cache(64);
    BlockCache::ReadAhead ra;
    std::mutex io;
    uint8_t buf[64];
    for (size_t b = 0; b < kBlocks; b++) {
        cache.read(1, file, raw.size(), b * BlockCache::kBlock, buf, sizeof buf, ra, io);
    }
    expect(cache.arena_bytes() == 64 * BlockCache::kBlock, "arena starts at 64 blocks");
    expect(cache.scratch_bytes() > 0 && cache.scratch_bytes() <= BlockCache::kMaxRun * BlockCache::kBlock,
           "multi-block read-ahead accounts for its reusable scratch buffer");

    cache.release_scratch();
    expect(cache.scratch_bytes() == 0, "release_scratch frees the scratch buffer");
    expect(cache.stats().blocks == 64, "release_scratch keeps cached blocks");

    cache.set_capacity(16);
    expect(cache.arena_bytes() == 16 * BlockCache::kBlock, "set_capacity shrinks arena to 16 blocks");
    expect(cache.stats().capacity == 16 && cache.stats().blocks == 16, "shrunk cache keeps 16 MRU blocks");
    expect(cache.scratch_bytes() == 0, "set_capacity releases scratch buffer");

    const size_t reads_after_shrink = reads;
    bool hit_ok = true;
    for (size_t b = kBlocks - 16; b < kBlocks; b++) {
        hit_ok = hit_ok && cache.read(1, file, raw.size(), b * BlockCache::kBlock, buf, sizeof buf, ra, io) &&
                 std::memcmp(buf, raw.data() + b * BlockCache::kBlock, sizeof buf) == 0;
    }
    expect(hit_ok && reads == reads_after_shrink, "the 16 MRU blocks still hit after shrinking");

    const bool old_ok = cache.read(1, file, raw.size(), 0, buf, sizeof buf, ra, io) &&
                        std::memcmp(buf, raw.data(), sizeof buf) == 0;
    expect(old_ok && reads == reads_after_shrink + 1, "an evicted older block re-reads cleanly after shrinking");

    {
        BlockCache::ScopedBoost boost(cache, 32);
        expect(cache.stats().capacity == 32 && cache.arena_bytes() == 32 * BlockCache::kBlock,
               "ScopedBoost temporarily grows a shrunk cache");
        {
            BlockCache::ScopedBoost nested(cache, 24);
            expect(cache.stats().capacity == 32, "nested ScopedBoost does not shrink an already larger cache");
        }
        expect(cache.stats().capacity == 32, "nested ScopedBoost exit preserves outer boosted capacity");
    }
    expect(cache.stats().capacity == 16 && cache.arena_bytes() == 16 * BlockCache::kBlock,
           "ScopedBoost restores the prior capacity and frees surplus arena on exit");

    // Overlapping out-of-order boosts (as when two threads load at once): the first exiting must not shrink while
    // the second is still active, and an inner larger boost raises capacity cleanly while restoring to 16 at the end.
    {
        auto b1 = std::make_unique<BlockCache::ScopedBoost>(cache, 32);
        expect(cache.stats().capacity == 32, "first overlapping boost grows to 32");
        auto b2 = std::make_unique<BlockCache::ScopedBoost>(cache, 64);
        expect(cache.stats().capacity == 64, "second overlapping boost grows further to 64");
        b1.reset();
        expect(cache.stats().capacity == 64, "releasing first overlapping boost keeps cache boosted while second lives");
        b2.reset();
        expect(cache.stats().capacity == 16 && cache.arena_bytes() == 16 * BlockCache::kBlock,
               "releasing final overlapping boost restores original baseline capacity");
    }

    // Heap headroom gating: low free heap skips the boost, partial headroom halves it cleanly.
    static size_t fake_free_bytes = 0;
    auto fake_probe = []() -> size_t { return fake_free_bytes; };
    BlockCache::set_free_heap_probe(fake_probe);
    {
        fake_free_bytes = BlockCache::kBoostHeadroomBytes;  // zero room above reserve
        BlockCache::ScopedBoost skipped(cache, 64);
        expect(cache.stats().capacity == 16, "ScopedBoost skips boost when free heap is at or below reserve");
    }
    {
        // Room for 32 blocks (32 * (4096 + ~32) ~ 132 KiB) but not 64 blocks (~264 KiB).
        fake_free_bytes = BlockCache::kBoostHeadroomBytes + 40 * BlockCache::kBlock;
        BlockCache::ScopedBoost halved(cache, 64);
        expect(cache.stats().capacity == 32, "ScopedBoost halves target to fit free heap headroom");
    }
    expect(cache.stats().capacity == 16, "halved ScopedBoost restores baseline on exit");
    BlockCache::set_free_heap_probe(nullptr);

    // Failed shrink under memory pressure must free the arena and drop cached blocks instead of staying boosted,
    // while a failed grow must keep the existing smaller arena intact.
    auto fail_alloc = [](size_t) -> void* { return nullptr; };
    {
        BlockCache::ScopedBoost boosted(cache, 64);
        expect(cache.stats().capacity == 64 && cache.arena_bytes() == 64 * BlockCache::kBlock,
               "ScopedBoost grows to 64 blocks before simulated OOM on shrink");
        BlockCache::set_alloc_for_tests(fail_alloc);
    }
    BlockCache::set_alloc_for_tests(nullptr);
    expect(cache.stats().capacity == 16 && cache.arena_bytes() == 0 && cache.stats().blocks == 0,
           "ScopedBoost exit frees boosted arena and drops cached blocks when shrink malloc fails");

    // Subsequent read lazily reallocates at the shrunk capacity and returns exact bytes.
    const bool after_drop_ok = cache.read(1, file, raw.size(), 2 * BlockCache::kBlock, buf, sizeof buf, ra, io) &&
                               std::memcmp(buf, raw.data() + 2 * BlockCache::kBlock, sizeof buf) == 0;
    expect(after_drop_ok && cache.arena_bytes() == 16 * BlockCache::kBlock && cache.stats().blocks >= 1,
           "reads after dropped-arena shrink lazily reallocate at the shrunk capacity");

    // Direct set_capacity grow failure leaves existing arena and cached blocks untouched.
    const size_t blocks_before_grow_fail = cache.stats().blocks;
    BlockCache::set_alloc_for_tests(fail_alloc);
    expect(!cache.set_capacity(64), "failed grow returns false");
    BlockCache::set_alloc_for_tests(nullptr);
    expect(cache.stats().capacity == 16 && cache.arena_bytes() == 16 * BlockCache::kBlock &&
               cache.stats().blocks == blocks_before_grow_fail,
           "failed grow keeps the existing arena and cached blocks");

    // Direct set_capacity shrink failure frees the arena and sets capacity to the smaller target.
    BlockCache::set_alloc_for_tests(fail_alloc);
    expect(cache.set_capacity(8), "shrink returns true when dropping arena on malloc failure");
    BlockCache::set_alloc_for_tests(nullptr);
    expect(cache.stats().capacity == 8 && cache.arena_bytes() == 0 && cache.stats().blocks == 0,
           "direct shrink failure drops arena and lowers capacity to target");
}

void frame_boost_and_miss_burst() {
    // 1. Explicit boost_for_frame + idempotence + end_frame restore + ScopedBoost overlap.
    BlockCache cache(16);
    std::vector<uint8_t> raw(256 * BlockCache::kBlock);
    for (size_t i = 0; i < raw.size(); i++) raw[i] = uint8_t((i * 13 + 7) & 0xFF);
    size_t reads = 0;
    CountingFile file(raw, &reads);
    BlockCache::ReadAhead ra;
    std::mutex io;
    uint8_t buf[32];
    expect(cache.read(1, file, raw.size(), 0, buf, sizeof buf, ra, io), "seed arena before frame boost");
    expect(cache.stats().capacity == 16, "cache starts at 16 blocks");

    cache.boost_for_frame(64);
    expect(cache.stats().capacity == 64 && cache.arena_bytes() == 64 * BlockCache::kBlock,
           "boost_for_frame grows cache to target");
    cache.boost_for_frame(64);  // idempotent within the same frame
    {
        BlockCache::ScopedBoost sb(cache, 32);
        cache.end_frame();
        expect(cache.stats().capacity == 64, "end_frame does not shrink while an overlapping ScopedBoost lives");
    }
    expect(cache.stats().capacity == 16 && cache.arena_bytes() == 16 * BlockCache::kBlock,
           "cache shrinks back to 16 once both frame boost and ScopedBoost end");

    // Normal boost_for_frame -> end_frame lifecycle.
    cache.boost_for_frame(64);
    expect(cache.stats().capacity == 64, "boost_for_frame can boost again on the next frame");
    cache.end_frame();
    expect(cache.stats().capacity == 16 && cache.arena_bytes() == 16 * BlockCache::kBlock,
           "end_frame restores baseline capacity and frees surplus arena");

    // 2. Low-headroom probe is tried at most once per frame.
    static size_t probe_calls = 0;
    static size_t probe_free = 0;
    auto counting_probe = []() -> size_t {
        probe_calls++;
        return probe_free;
    };
    probe_calls = 0;
    probe_free = BlockCache::kBoostHeadroomBytes;  // no headroom
    BlockCache::set_free_heap_probe(counting_probe);
    cache.boost_for_frame(64);
    cache.boost_for_frame(64);
    cache.boost_for_frame(64);
    expect(probe_calls == 1 && cache.stats().capacity == 16,
           "low-headroom boost_for_frame probes free heap at most once per frame");
    cache.end_frame();
    probe_free = BlockCache::kBoostHeadroomBytes + 128 * BlockCache::kBlock;
    cache.boost_for_frame(64);
    expect(probe_calls == 2 && cache.stats().capacity == 64,
           "after end_frame, boost_for_frame probes again and boosts when headroom returns");
    cache.end_frame();
    BlockCache::set_free_heap_probe(nullptr);

    // 3. Post-startup miss-burst auto-boost: < threshold stays small, >= threshold auto-boosts until end_frame.
    BlockCache burst(BlockCache::kPostStartupBlocks);
    burst.set_post_startup_for_tests(true);
    std::vector<uint8_t> big(4096 * BlockCache::kBlock, 0x5A);
    size_t burst_reads = 0;
    CountingFile big_file(big, &burst_reads);
    BlockCache::ReadAhead bra;
    // Spread reads far apart (> kBandRadius) so each read is a distinct single-block miss.
    for (size_t i = 0; i < BlockCache::kFrameMissBurstThreshold - 1; i++) {
        const uint64_t off = (i * 600) % 3600 * BlockCache::kBlock;
        expect(burst.read(1, big_file, big.size(), off, buf, sizeof buf, bra, io), "sub-threshold miss read ok");
    }
    expect(burst.stats().capacity == BlockCache::kPostStartupBlocks,
           "fewer than kFrameMissBurstThreshold misses in a frame does not auto-boost");
    burst.end_frame();

    // Now trigger kFrameMissBurstThreshold misses in a single frame.
    for (size_t i = 0; i < BlockCache::kFrameMissBurstThreshold; i++) {
        const uint64_t off = (i * 389 + 17) % 3900 * BlockCache::kBlock;
        expect(burst.read(2, big_file, big.size(), off, buf, sizeof buf, bra, io), "burst miss read ok");
    }
    expect(burst.stats().capacity == BlockCache::kSceneLoadBlocks,
           "miss burst in a post-startup frame auto-boosts to kSceneLoadBlocks");
    burst.end_frame();
    expect(burst.stats().capacity == BlockCache::kPostStartupBlocks,
           "end_frame restores post-startup capacity after miss-burst auto-boost");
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

}  // namespace

int main() {
    random_and_large();
    interleaved_regions();
    dense_band_clustering();
    concurrent_dedup();
    shrink_and_scratch();
    frame_boost_and_miss_burst();
    sequential_scan();
    std::printf("serialize read cache: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
