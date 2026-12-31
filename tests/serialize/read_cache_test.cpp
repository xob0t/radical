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
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "heap.h"
#include "serialize/block_cache.h"
#include "serialize/io.h"
#include "serialize/serialized_file.h"
#include "test_runner.h"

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

#ifdef RADICAL_READ_ORDER_TRACE
void trace_ranges() {
    std::vector<uint64_t> offsets;
    auto bytes = build_synthetic_file(2, 16, 0, offsets);
    size_t reads = 0;
    auto sf = SerializedFile::open(std::make_unique<CountingFile>(bytes, &reads), "trace.assets", nullptr, nullptr);
    expect(sf != nullptr, "open trace fixture");
    if (!sf) return;
    reads = 0;
    static std::vector<uint64_t> seen;
    read_order_observer = [](const std::string& name, uint64_t offset, size_t n) {
        expect(name == "trace.assets" && n == 4, "trace name and length");
        seen.push_back(offset);
    };
    uint8_t buf[4];
    sf->read_range(offsets[1], buf, 4);
    sf->read_range(offsets[0] + 1, buf, 4);
    sf->read_range(offsets[1], buf, 4);
    sf->read_range(offsets[1], buf, 0);
    sf->read_range(bytes.size(), buf, 4);
    expect(sf->prefetch_ranges({{offsets[0], 16}}, 0, 16) == 16, "prefetch trace fixture");
    expect(sf->read_range(offsets[0] + 8, buf, 4) && sf->prefetch_served() == 4, "read from prefetch");
    std::thread([&] { sf->read_range(offsets[0], buf, 4); }).join();
    read_order_observer = nullptr;
    sf->read_range(offsets[0], buf, 4);
    expect(reads == 2 && seen == std::vector<uint64_t>{offsets[1], offsets[0] + 1, offsets[1], offsets[0] + 8},
           "trace valid reads in order including cache and prefetch hits on the recording thread only");
}
#endif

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
    auto drain_quiet_frames = [](BlockCache& c) {
        // One end_frame() ends the busy frame; kFrameBoostQuietFrames more quiet frames trigger shrink.
        for (size_t i = 0; i <= BlockCache::kFrameBoostQuietFrames; i++) c.end_frame();
    };

    // 1. Explicit boost_for_frame + idempotence + hysteresis + ScopedBoost overlap.
    BlockCache cache(16);
    std::vector<uint8_t> raw(256 * BlockCache::kBlock);
    for (size_t i = 0; i < raw.size(); i++) raw[i] = uint8_t((i * 13 + 7) & 0xFF);
    size_t reads = 0;
    CountingFile file(raw, &reads);
    BlockCache::ReadAhead ra;
    std::mutex io;
    uint8_t buf[32];
    expect(cache.read(1, file, raw.size(), 0, buf, sizeof buf, ra, io), "seed arena before frame boost");
    expect(cache.stats().capacity == 16 && cache.stats().frame_boosts == 0, "cache starts at 16 blocks");

    cache.boost_for_frame(64);
    expect(cache.stats().capacity == 64 && cache.arena_bytes() == 64 * BlockCache::kBlock &&
               cache.stats().frame_boosts == 1,
           "boost_for_frame grows cache to target and increments frame_boosts");
    cache.boost_for_frame(64);  // idempotent within the same frame
    expect(cache.stats().frame_boosts == 1, "repeat boost_for_frame in same frame does not increment frame_boosts");
    {
        BlockCache::ScopedBoost sb(cache, 32);
        drain_quiet_frames(cache);
        expect(cache.stats().capacity == 64, "end_frame does not shrink while an overlapping ScopedBoost lives");
    }
    expect(cache.stats().capacity == 16 && cache.arena_bytes() == 16 * BlockCache::kBlock,
           "cache shrinks back to 16 once both frame boost and ScopedBoost end");

    // Normal boost_for_frame -> hysteresis (stays warm until kFrameBoostQuietFrames quiet frames).
    cache.boost_for_frame(64);
    expect(cache.stats().capacity == 64 && cache.stats().frame_boosts == 2,
           "boost_for_frame can boost again after shrinking");
    cache.end_frame();  // end of busy frame
    expect(cache.stats().capacity == 64, "boost stays warm immediately after the busy frame");
    for (size_t q = 1; q < BlockCache::kFrameBoostQuietFrames; q++) {
        cache.end_frame();
        expect(cache.stats().capacity == 64, "boost stays warm before reaching kFrameBoostQuietFrames quiet frames");
    }
    cache.end_frame();  // kFrameBoostQuietFrames-th quiet frame -> shrink
    expect(cache.stats().capacity == 16 && cache.arena_bytes() == 16 * BlockCache::kBlock,
           "end_frame restores baseline capacity after kFrameBoostQuietFrames consecutive quiet frames");

    // 2. Low-headroom probe is tried at most once per frame and does not count as a frame boost.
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
    expect(probe_calls == 1 && cache.stats().capacity == 16 && cache.stats().frame_boosts == 2,
           "low-headroom boost_for_frame probes free heap at most once per frame and skips counter");
    cache.end_frame();
    probe_free = BlockCache::kBoostHeadroomBytes + 128 * BlockCache::kBlock;
    cache.boost_for_frame(64);
    expect(probe_calls == 2 && cache.stats().capacity == 64 && cache.stats().frame_boosts == 3,
           "after end_frame, boost_for_frame probes again and boosts when headroom returns");
    drain_quiet_frames(cache);
    expect(cache.stats().capacity == 16, "cache shrinks back after quiet frames");
    BlockCache::set_free_heap_probe(nullptr);

    // 3. Startup misses are reset when entering post-startup so a single frame-1 miss cannot boost.
    std::vector<uint8_t> big(8192 * BlockCache::kBlock, 0x5A);
    size_t burst_reads = 0;
    CountingFile big_file(big, &burst_reads);
    {
        BlockCache startup(BlockCache::kPostStartupBlocks);
        BlockCache::ReadAhead sra;
        for (size_t i = 0; i < 20; i++) {
            const uint64_t off = (i * 700 % 8000) * BlockCache::kBlock;
            expect(startup.read(1, big_file, big.size(), off, buf, sizeof buf, sra, io), "startup miss read ok");
        }
        startup.set_post_startup_for_tests(true);
        expect(startup.read(1, big_file, big.size(), 7777ull * BlockCache::kBlock, buf, sizeof buf, sra, io),
               "single frame-1 miss read ok");
        expect(startup.stats().capacity == BlockCache::kPostStartupBlocks && startup.stats().frame_boosts == 0,
               "startup misses do not carry across shrink_after_startup into frame 1");
    }

    // 4. Post-startup miss-burst auto-boost + hysteresis under steady miss rate (no grow/shrink thrashing).
    BlockCache burst(BlockCache::kPostStartupBlocks);
    burst.set_post_startup_for_tests(true);
    BlockCache::ReadAhead bra;
    // Spread reads far apart (> kBandRadius) so each read is a distinct single-block miss.
    for (size_t i = 0; i < BlockCache::kFrameMissBurstThreshold - 1; i++) {
        const uint64_t off = (i * 600) % 3600 * BlockCache::kBlock;
        expect(burst.read(1, big_file, big.size(), off, buf, sizeof buf, bra, io), "sub-threshold miss read ok");
    }
    expect(burst.stats().capacity == BlockCache::kPostStartupBlocks && burst.stats().frame_boosts == 0,
           "fewer than kFrameMissBurstThreshold misses in a frame does not auto-boost");
    burst.end_frame();

    // Steady miss rate across 4 frames: frame 0 boosts once; frames 1..3 keep the warm arena with zero resize allocs.
    static size_t arena_allocs = 0;
    auto counting_alloc = [](size_t n) -> void* {
        if (n >= BlockCache::kPostStartupBlocks * BlockCache::kBlock) arena_allocs++;
        return std::malloc(n);
    };
    BlockCache::set_alloc_for_tests(counting_alloc);
    for (int f = 0; f < 4; f++) {
        arena_allocs = 0;
        for (size_t i = 0; i < BlockCache::kFrameMissBurstThreshold; i++) {
            const uint64_t off = ((size_t(f) * BlockCache::kFrameMissBurstThreshold + i) * 997 % 8000) * BlockCache::kBlock;
            expect(burst.read(2, big_file, big.size(), off, buf, sizeof buf, bra, io), "burst miss read ok");
        }
        expect(burst.stats().capacity == BlockCache::kSceneLoadBlocks,
               "miss burst in post-startup frame keeps capacity at kSceneLoadBlocks");
        burst.end_frame();
        if (f > 0) {
            expect(arena_allocs == 0 && burst.stats().capacity == BlockCache::kSceneLoadBlocks,
                   "steady miss rate does not thrash grow/shrink across consecutive frames");
        }
    }
    BlockCache::set_alloc_for_tests(nullptr);
    expect(burst.stats().frame_boosts == 1, "4 consecutive busy frames count as a single frame boost");
    for (size_t q = 0; q < BlockCache::kFrameBoostQuietFrames; q++) burst.end_frame();
    expect(burst.stats().capacity == BlockCache::kPostStartupBlocks,
           "after kFrameBoostQuietFrames quiet frames, auto-boosted cache shrinks back to post-startup capacity");

    // 5. Emergency OOM release drops arena + cancels active frame boost without allocating.
    burst.boost_for_frame(BlockCache::kSceneLoadBlocks);
    expect(burst.stats().capacity == BlockCache::kSceneLoadBlocks &&
               burst.arena_bytes() == BlockCache::kSceneLoadBlocks * BlockCache::kBlock,
           "cache boosted before simulated OOM release");
    const size_t freed = burst.try_release_for_oom();
    expect(freed >= BlockCache::kSceneLoadBlocks * BlockCache::kBlock,
           "try_release_for_oom frees boosted arena and reports bytes freed");
    expect(burst.arena_bytes() == 0 && burst.scratch_bytes() == 0 &&
               burst.stats().capacity == BlockCache::kPostStartupBlocks && burst.stats().blocks == 0,
           "try_release_for_oom cancels active frame boost and drops arena/scratch");
    expect(burst.try_release_for_oom() == 0, "second try_release_for_oom returns 0 once nothing is held");
    // Same-frame boost is suppressed right after OOM drop; next read lazily reallocates at baseline capacity.
    burst.boost_for_frame(BlockCache::kSceneLoadBlocks);
    expect(burst.stats().capacity == BlockCache::kPostStartupBlocks,
           "same-frame boost is suppressed after an OOM drop");
    expect(burst.read(2, big_file, big.size(), 123 * BlockCache::kBlock, buf, sizeof buf, bra, io),
           "read after OOM drop succeeds");
    expect(burst.arena_bytes() == BlockCache::kPostStartupBlocks * BlockCache::kBlock &&
               burst.stats().capacity == BlockCache::kPostStartupBlocks,
           "read after OOM drop lazily reallocates at baseline capacity");
    burst.end_frame();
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

// First-use read-ahead (serialize/prefetch.h, SerializedFile::prefetch_ranges): listed objects are read as a few long
// reads and served from memory, each chunk freed once all of its objects were read; unlisted reads go to the file.
void prefetch_read_ahead() {
    using namespace radical::serialize::prefetch;
    // plan_runs: sorted, gaps up to `gap` read through, runs capped, duplicates once.
    {
        std::vector<Range> rs = {{10000, 100}, {0, 100}, {150, 50}, {0, 100}, {5000, 10}, {300000, 200000}};
        std::vector<Run> runs = plan_runs(rs, 1024, 64 * 1024);
        expect(runs.size() == 4, "plan_runs: 4 reads (0-200, 5000, 10000, the long one)");
        expect(runs.size() == 4 && runs[0].offset == 0 && runs[0].size == 200 && runs[0].ranges.size() == 2,
               "plan_runs: close ranges share a read, the duplicate is listed once");
        expect(runs.size() == 4 && runs[3].size == 200000, "plan_runs: a range over max_run gets its own read");
        std::vector<Run> wide = plan_runs(rs, 16 * 1024, 64 * 1024);
        expect(wide.size() == 2 && wide[0].size == 10100, "plan_runs: a wider gap merges more");
    }
    const size_t kCount = 400, kSize = 300;
    std::vector<uint64_t> offsets;
    std::vector<uint8_t> bytes = build_synthetic_file(kCount, kSize, 64, offsets, 40, 20000);
    size_t reads = 0, read_bytes = 0;
    std::string err;
    auto sf = SerializedFile::open(std::make_unique<CountingFile>(bytes, &reads, &read_bytes), "ahead.assets", nullptr,
                                   &err);
    expect(sf != nullptr, ("open read-ahead SerializedFile: " + err).c_str());
    if (!sf) return;
    // Every 7th object, listed out of order.
    std::vector<Range> listed;
    for (size_t i = kCount; i-- > 0;)
        if (i % 7 == 0) listed.push_back({offsets[i], uint32_t(kSize)});
    reads = read_bytes = 0;
    const size_t held0 = held_bytes().load();
    bool ok = false;
    const size_t got = sf->prefetch_ranges(listed, 16 * 1024, 128 * 1024, &ok);
    expect(ok && got > 0, "prefetch_ranges reads the listed objects");
    expect(reads <= 12, "prefetch_ranges: 58 scattered objects in at most 12 reads");
    expect(held_bytes().load() == held0 + sf->prefetched_bytes(), "held_bytes counts the store");
    reads = 0;
    std::vector<uint8_t> buf;
    bool exact = true;
    for (size_t i = 0; i < kCount; i += 7) {
        const ObjectInfo* oi = sf->find(int64_t(i + 1));
        exact = exact && oi && sf->read_object(*oi, buf) && same(buf, bytes, offsets[i], kSize);
    }
    expect(exact, "read-ahead objects read back exactly");
    expect(reads == 0, "and without touching the file");
    // The loader may read an object twice in one load: a used chunk stays until room is needed, a while later.
    for (size_t i = 0; i < kCount; i += 7) {
        const ObjectInfo* oi = sf->find(int64_t(i + 1));
        exact = exact && oi && sf->read_object(*oi, buf) && same(buf, bytes, offsets[i], kSize);
    }
    expect(exact && reads == 0, "a second read of a used object is still served");
    expect(evict_used_everywhere() == 0 && sf->prefetched_bytes() > 0, "used chunks stay for kUsedKeepNs");
    std::this_thread::sleep_for(std::chrono::nanoseconds(Store::kUsedKeepNs + 20'000'000));
    expect(evict_used_everywhere() > 0 && sf->prefetched_bytes() == 0 && held_bytes().load() == held0,
           "then evict_used frees every chunk whose objects were all read");
    // An unlisted object goes to the file as before.
    const ObjectInfo* other = sf->find(2);
    expect(other && sf->read_object(*other, buf) && same(buf, bytes, offsets[1], kSize) && reads > 0,
           "an unlisted object is read from the file");
    // A streamed read (in windows) counts its object as read when a window reaches its last byte.
    std::vector<Range> one = {{offsets[3], uint32_t(kSize)}};
    sf->prefetch_ranges(one, 0, 128 * 1024);
    uint8_t part[100];
    expect(sf->read_range(offsets[3], part, 100) && sf->read_range(offsets[3] + 200, part, 100) &&
               sf->prefetched_bytes() == kSize,
           "windows of a streamed object are served");
    std::this_thread::sleep_for(std::chrono::nanoseconds(Store::kUsedKeepNs + 20'000'000));
    expect(evict_used_everywhere() == kSize && sf->prefetched_bytes() == 0,
           "the window reaching the object's end counts it as read");
    sf->prefetch_ranges(one, 0, 128 * 1024);
    expect(sf->read_range(offsets[3], part, 100) && evict_used_everywhere() == 0 && sf->prefetched_bytes() == kSize,
           "an object read only in part isn't used up");
    sf->drop_prefetched();
    // Dropped: nothing held.
    sf->prefetch_ranges(listed, 16 * 1024, 128 * 1024);
    expect(sf->drop_prefetched() > 0 && sf->prefetched_bytes() == 0 && held_bytes().load() == held0,
           "drop_prefetched frees what wasn't read");
    // Non-blocking emergency OOM clear drops every store's chunks and returns 0 on repeat.
    sf->prefetch_ranges(listed, 16 * 1024, 128 * 1024);
    const size_t oom_before = sf->prefetched_bytes();
    expect(oom_before > 0 && try_clear_everywhere_for_oom() == oom_before && sf->prefetched_bytes() == 0 &&
               held_bytes().load() == held0 && try_clear_everywhere_for_oom() == 0,
           "try_clear_everywhere_for_oom drops all prefetched chunks once");
    // A run that overlaps a held chunk is dropped, and the runs after it are still kept.
    {
        std::vector<Range> first = {{offsets[0], uint32_t(kSize)}};
        sf->prefetch_ranges(first, 0, 128 * 1024);
        std::vector<Range> both = {{offsets[0], uint32_t(kSize)}, {offsets[200], uint32_t(kSize)}};
        sf->prefetch_ranges(both, 0, 128 * 1024);
        reads = 0;
        const ObjectInfo* far = sf->find(201);
        expect(far && sf->read_object(*far, buf) && same(buf, bytes, offsets[200], kSize) && reads == 0,
               "an overlapping run doesn't stop the reads after it");
        sf->drop_prefetched();
    }
    // A reader of an older generation (its job cancelled) publishes nothing.
    const uint64_t old_gen = generation().load();
    generation()++;
    expect(sf->prefetch_ranges(listed, 16 * 1024, 128 * 1024, nullptr, old_gen) == 0 && sf->prefetched_bytes() == 0 &&
               held_bytes().load() == held0,
           "a cancelled generation's reads are dropped at publication");
}

// Chunked <= 1 MiB arena allocations, cross-chunk reads, partial-OOM rollback without leaks,
// smooth band_cluster_blocks scaling without a 4 KiB cliff, and realistic late-session Vita boosts.
void chunked_arena_and_smooth_clustering() {
    // 1. Every single arena allocation stays <= kChunkBytes (1 MiB) so boosted caches reuse
    //    pooled heap slabs (e.g. Vita's 4 MiB TLSF pools) instead of demanding contiguous 8-12 MiB.
    {
        BlockCache uninit(16);
        expect(!uninit.set_capacity(SIZE_MAX) && uninit.stats().capacity == 16,
               "set_capacity(SIZE_MAX) rejects overflow before lazy arena init");
    }
    static size_t max_alloc = 0;
    auto track_max_alloc = [](size_t n) -> void* {
        if (n > max_alloc) max_alloc = n;
        return std::malloc(n);
    };
    const size_t kFileBlocks = 640;
    std::vector<uint8_t> raw(kFileBlocks * BlockCache::kBlock);
    for (size_t i = 0; i < raw.size(); i++) raw[i] = uint8_t((i * 41 + 9) & 0xFF);
    size_t reads = 0;
    CountingFile file(raw, &reads);
    std::mutex io;
    uint8_t buf[128];

    max_alloc = 0;
    BlockCache::set_alloc_for_tests(track_max_alloc);
    {
        BlockCache startup(BlockCache::kVitaStartupBlocks);  // 3072 blocks = 12 MiB
        BlockCache::ReadAhead ra;
        expect(startup.read(1, file, raw.size(), 0, buf, sizeof buf, ra, io), "startup 12 MiB chunked read ok");
        expect(startup.arena_bytes() == BlockCache::kVitaStartupBlocks * BlockCache::kBlock,
               "startup 12 MiB cache accounts exact arena bytes across chunks");
        expect(max_alloc > 0 && max_alloc <= BlockCache::kChunkBytes,
               "12 MiB startup cache makes no single allocation larger than kChunkBytes (1 MiB)");
    }
    max_alloc = 0;
    {
        BlockCache cache(BlockCache::kPostStartupBlocks);  // 256 blocks = 1 MiB
        BlockCache::ReadAhead ra;
        // Fill all 256 blocks of chunk 0 (cap total at 256 blocks so sequential read-ahead does not
        // prefetch past block 255 and evict early blocks before the grow).
        const uint64_t seed_total = 256 * BlockCache::kBlock;
        for (size_t b = 0; b < 256; b++) {
            const uint64_t off = b * BlockCache::kBlock + 32;
            expect(cache.read(1, file, seed_total, off, buf, sizeof buf, ra, io) &&
                       std::memcmp(buf, raw.data() + off, sizeof buf) == 0,
                   "chunk 0 fill read matches");
        }
        // Grow across chunk boundaries: 256 -> 2048 blocks (8 MiB), preserving chunk 0 in place.
        expect(cache.set_capacity(BlockCache::kSceneLoadBlocks), "chunked grow 256 -> 2048 succeeds");
        expect(cache.arena_bytes() == BlockCache::kSceneLoadBlocks * BlockCache::kBlock,
               "grown chunked arena reports 8 MiB");
        expect(max_alloc <= BlockCache::kChunkBytes,
               "growing 256 -> 2048 makes no single allocation larger than 1 MiB");

        // All 256 blocks from chunk 0 still hit with 0 file reads and exact bytes.
        const size_t reads_before_hit = reads;
        bool chunk0_ok = true;
        for (size_t b = 0; b < 256; b++) {
            const uint64_t off = b * BlockCache::kBlock + 32;
            chunk0_ok = chunk0_ok && cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io) &&
                        std::memcmp(buf, raw.data() + off, sizeof buf) == 0;
        }
        expect(chunk0_ok && reads == reads_before_hit,
               "chunked grow preserves all cached blocks in existing chunks without re-reading");

        // Read spanning across chunk 0 -> chunk 1 boundary (blocks 255 and 256) and into chunk 2 (block 512).
        for (size_t b = 256; b < kFileBlocks; b++) {
            const uint64_t off = b * BlockCache::kBlock + 16;
            expect(cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io) &&
                       std::memcmp(buf, raw.data() + off, sizeof buf) == 0,
                   "reads into chunks 1..2 match");
        }
        std::vector<uint8_t> cross(BlockCache::kBlock * 2);
        const uint64_t cross_off = 255 * BlockCache::kBlock + 2048;
        const size_t reads_before_cross = reads;
        expect(cache.read(1, file, raw.size(), cross_off, cross.data(), cross.size(), ra, io) &&
                   std::memcmp(cross.data(), raw.data() + cross_off, cross.size()) == 0 &&
                   reads == reads_before_cross,
               "read spanning chunk 0/1 boundary hits cache with exact bytes");

        // Shrink 2048 -> 256 and verify MRU blocks (from chunk 1/2) survive intact.
        expect(cache.set_capacity(BlockCache::kPostStartupBlocks), "chunked shrink 2048 -> 256 succeeds");
        expect(cache.arena_bytes() == BlockCache::kPostStartupBlocks * BlockCache::kBlock &&
                   cache.stats().blocks == BlockCache::kPostStartupBlocks,
               "shrunk chunked cache keeps 256 MRU blocks and 1 MiB arena");
        const size_t reads_after_shrink = reads;
        expect(cache.read(1, file, raw.size(), cross_off, cross.data(), cross.size(), ra, io) &&
                   std::memcmp(cross.data(), raw.data() + cross_off, cross.size()) == 0 &&
                   reads == reads_after_shrink,
               "most-recently-used cross-chunk blocks remain cached after chunked shrink");
    }
    BlockCache::set_alloc_for_tests(nullptr);

    // 2. Partial-OOM rollback during chunked grow (both aligned 256->2048 and partial-tail 300->1024):
    //    must return false, free any newly allocated chunks, and leave existing cached data intact.
    static int fail_after_n = 0;
    auto fail_on_nth = [](size_t n) -> void* {
        if (fail_after_n <= 0) return nullptr;
        fail_after_n--;
        return std::malloc(n);
    };
    {
        BlockCache cache(256);
        BlockCache::ReadAhead ra;
        const uint64_t seed256 = 256 * BlockCache::kBlock;
        for (size_t b = 0; b < 256; b++) {
            const uint64_t off = b * BlockCache::kBlock + 64;
            expect(cache.read(1, file, seed256, off, buf, sizeof buf, ra, io), "seed 256 blocks");
        }
        // Allow new_chunks array, new_slots, and 2 new chunks, then fail on the 3rd new chunk (5th alloc).
        fail_after_n = 4;
        BlockCache::set_alloc_for_tests(fail_on_nth);
        expect(!cache.set_capacity(BlockCache::kSceneLoadBlocks),
               "partial-OOM during chunked grow 256 -> 2048 returns false");
        BlockCache::set_alloc_for_tests(nullptr);
        expect(cache.stats().capacity == 256 && cache.arena_bytes() == 256 * BlockCache::kBlock &&
                   cache.stats().blocks == 256,
               "partial-OOM rollback leaves 256-block capacity and arena untouched");
        const size_t r0 = reads;
        bool intact = true;
        for (size_t b = 0; b < 256; b++) {
            const uint64_t off = b * BlockCache::kBlock + 64;
            intact = intact && cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io) &&
                     std::memcmp(buf, raw.data() + off, sizeof buf) == 0;
        }
        expect(intact && reads == r0, "all 256 cached blocks still hit with exact bytes after partial-OOM rollback");
        expect(cache.set_capacity(BlockCache::kSceneLoadBlocks),
               "subsequent chunked grow succeeds cleanly after partial-OOM rollback");
    }
    {
        // Partial-tail grow 300 -> 1024: fail on chunk 2 AFTER replacement chunk 1 was allocated.
        BlockCache cache(300);
        BlockCache::ReadAhead ra;
        const uint64_t seed300 = 300 * BlockCache::kBlock;
        for (size_t b = 0; b < 300; b++) {
            const uint64_t off = b * BlockCache::kBlock + 8;
            expect(cache.read(1, file, seed300, off, buf, sizeof buf, ra, io), "seed 300 blocks");
        }
        fail_after_n = 3;  // new_chunks (1), new_slots (2), replacement chunk 1 (3), fail chunk 2 (4)
        BlockCache::set_alloc_for_tests(fail_on_nth);
        expect(!cache.set_capacity(1024), "partial-OOM during partial-tail grow 300 -> 1024 returns false");
        BlockCache::set_alloc_for_tests(nullptr);
        expect(cache.stats().capacity == 300 && cache.arena_bytes() == 300 * BlockCache::kBlock &&
                   cache.stats().blocks == 300,
               "partial-tail OOM rollback preserves 300-block arena");
        const size_t r0 = reads;
        bool intact = true;
        for (size_t b = 0; b < 300; b++) {
            const uint64_t off = b * BlockCache::kBlock + 8;
            intact = intact && cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io) &&
                     std::memcmp(buf, raw.data() + off, sizeof buf) == 0;
        }
        expect(intact && reads == r0,
               "all 300 cached blocks (including partial chunk 1) stay intact after partial-tail OOM rollback");
        // Now succeed and verify partial chunk 1 data copied into full chunk 1.
        expect(cache.set_capacity(1024) && cache.arena_bytes() == 1024 * BlockCache::kBlock,
               "partial-tail grow 300 -> 1024 succeeds once memory is available");
        intact = true;
        for (size_t b = 0; b < 300; b++) {
            const uint64_t off = b * BlockCache::kBlock + 8;
            intact = intact && cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io) &&
                     std::memcmp(buf, raw.data() + off, sizeof buf) == 0;
        }
        expect(intact && reads == r0, "partial-tail grow preserves all 300 cached blocks without re-reading");
    }

    // 3. Smooth band_cluster_blocks scaling (no 32 KiB -> 4 KiB cliff below 2048 blocks).
    expect(BlockCache::band_cluster_blocks(1) == 1 && BlockCache::band_cluster_blocks(16) == 1 &&
               BlockCache::band_cluster_blocks(63) == 1,
           "tiny caches (< 64 blocks) use 1-block clusters");
    expect(BlockCache::band_cluster_blocks(64) == 2 && BlockCache::band_cluster_blocks(256) == 2 &&
               BlockCache::band_cluster_blocks(511) == 2,
           "256-block (1 MiB) cache uses 2-block (8 KiB) clusters");
    expect(BlockCache::band_cluster_blocks(512) == 4 && BlockCache::band_cluster_blocks(1023) == 4,
           "512-block (2 MiB) cache uses 4-block (16 KiB) clusters");
    expect(BlockCache::band_cluster_blocks(1024) == 8 && BlockCache::band_cluster_blocks(2048) == 8 &&
               BlockCache::band_cluster_blocks(3071) == 8,
           "1024- and 2048-block (4-8 MiB) caches use 8-block (32 KiB) clusters");
    expect(BlockCache::band_cluster_blocks(3072) == 16 && BlockCache::band_cluster_blocks(4096) == 16,
           "3072+ block (>= 12 MiB) caches use 16-block (64 KiB) clusters");

    // End-to-end dense-band read counts across 256 random-order blocks at every tier.
    auto measure_band_reads = [&](size_t cap) -> size_t {
        const size_t kBandBlocks = 256;
        size_t r = 0;
        CountingFile band_file(std::vector<uint8_t>(raw.begin(), raw.begin() + kBandBlocks * BlockCache::kBlock), &r);
        BlockCache bc(cap);
        BlockCache::ReadAhead ra;
        bool ok = true;
        uint8_t tmp[64];
        for (size_t step = 0; step < kBandBlocks; step++) {
            const size_t blk = (step * 73) % kBandBlocks;
            const uint64_t off = uint64_t(blk) * BlockCache::kBlock + 128;
            ok = ok && bc.read(1, band_file, kBandBlocks * BlockCache::kBlock, off, tmp, sizeof tmp, ra, io) &&
                 std::memcmp(tmp, raw.data() + off, sizeof tmp) == 0;
        }
        expect(ok, "dense band reads return exact bytes across all cluster tiers");
        return r;
    };
    expect(measure_band_reads(3072) <= 24, "3072-block cache clusters 256 random blocks to <= 24 reads (64 KiB)");
    expect(measure_band_reads(2048) <= 40, "2048-block cache clusters 256 random blocks to <= 40 reads (32 KiB)");
    expect(measure_band_reads(1024) <= 40, "1024-block cache still clusters to <= 40 reads (32 KiB, no 4 KiB cliff)");
    expect(measure_band_reads(512) <= 72, "512-block cache clusters to <= 72 reads (16 KiB)");
    expect(measure_band_reads(256) <= 140, "256-block post-startup cache clusters to <= 140 reads (8 KiB)");

    // 4. Realistic late-session Vita headroom (151 MiB committed / 100 MiB live / 74 MiB kernel free):
    //    headroom = 26 MiB kernel growth + 38.25 MiB reusable TLSF = 64.25 MiB (and even under tighter
    //    20 MiB headroom, boost_for_frame & ScopedBoost reach full 2048 blocks without double-counting).
    static size_t vita_probe_bytes = 0;
    auto vita_probe = []() -> size_t { return vita_probe_bytes; };
    BlockCache::set_free_heap_probe(vita_probe);
    {
        BlockCache cache(BlockCache::kPostStartupBlocks);
        BlockCache::ReadAhead ra;
        expect(cache.read(1, file, raw.size(), 0, buf, sizeof buf, ra, io), "seed late-Vita cache");
        // Realistic late-session Vita headroom: 26 MiB growth + 38.25 MiB reusable = 64.25 MiB.
        vita_probe_bytes = (26u << 20) + ((51u << 20) / 4) * 3;
        {
            BlockCache::ScopedBoost sb(cache, BlockCache::kSceneLoadBlocks);
            expect(cache.stats().capacity == BlockCache::kSceneLoadBlocks,
                   "ScopedBoost reaches full 2048 blocks under late-session Vita headroom");
        }
        expect(cache.stats().capacity == BlockCache::kPostStartupBlocks, "ScopedBoost restores 256 blocks");

        // Even at tight 12 MiB headroom (e.g. 0 growth + 12 MiB reusable TLSF), incremental grow of 7.06 MiB
        // plus 4 MiB kBoostHeadroomBytes fits cleanly to full 2048 blocks!
        vita_probe_bytes = 12u << 20;
        cache.boost_for_frame(BlockCache::kSceneLoadBlocks);
        expect(cache.stats().capacity == BlockCache::kSceneLoadBlocks,
               "boost_for_frame reaches full 2048 blocks with 12 MiB headroom (4 MiB reserve + 7.06 MiB delta)");
        for (size_t i = 0; i <= BlockCache::kFrameBoostQuietFrames; i++) cache.end_frame();
        expect(cache.stats().capacity == BlockCache::kPostStartupBlocks, "frame boost restores after quiet frames");

        // Tighter 9 MiB headroom halves cleanly to 1024 blocks (4 MiB, 32 KiB clusters) instead of starving.
        vita_probe_bytes = 9u << 20;
        {
            BlockCache::ScopedBoost sb(cache, BlockCache::kSceneLoadBlocks);
            expect(cache.stats().capacity == 1024,
                   "9 MiB headroom halves cleanly to 1024 blocks (4 MiB, 32 KiB clusters)");
        }
    }
    BlockCache::set_free_heap_probe(nullptr);
}

struct SimKernel {
    static inline size_t remaining = 320 * radical::vita::MiB;
    static inline int next_id = 1;
    struct Block {
        void* base;
        size_t bytes;
    };
    static inline std::map<int, Block> blocks;

    static size_t available() { return remaining; }
    static void* acquire(size_t size, int& uid) {
        if (remaining < radical::vita::emergency_reserve || size > remaining - radical::vita::emergency_reserve)
            return nullptr;
        void* p = ::operator new(size, std::align_val_t(4096));
        remaining -= size;
        uid = next_id++;
        blocks.emplace(uid, Block{p, size});
        return p;
    }
    static void release(int uid, void* base) {
        auto block = blocks.at(uid);
        ::operator delete(base, std::align_val_t(4096));
        remaining += block.bytes;
        blocks.erase(uid);
    }
};

// End-to-end BlockCache + Vita Heap<FakeKernel> integration:
// - PlagueRootLevel #8 state (47 MiB kernel free < 48 MiB soft_reserve, ~89 MiB idle TLSF pools):
//   soft_headroom + allocate_soft boosts cleanly to 2048 blocks (8 MiB, 32 KiB clusters) with 0 kernel allocs.
// - Fragmented TLSF pools at 47 MiB kernel free: allocate_soft fails cleanly with 0 kernel emergency drain.
// - Mid-grow soft_alloc rollback & tier halving (2048 -> 1024), strict separation of soft_alloc vs base/shrink
//   alloc_mem, set_alloc_for_tests precedence, and cold/OOM-dropped arena soft boost.
void soft_alloc_and_vita_plague_restart() {
    using namespace radical::vita;

    static Heap<SimKernel>* g_sim_heap = nullptr;
    static std::vector<void*>* g_sim_ptrs = nullptr;
    auto sim_probe = []() -> size_t { return g_sim_heap->soft_headroom(192 * MiB); };
    // PC std::free cannot free directly into Heap<SimKernel>, so mirror each Heap::allocate_soft
    // decision with a std::malloc block for BlockCache while exercising real TLSF pool placement.
    auto sim_soft_alloc = [](size_t n) -> void* {
        void* hp = g_sim_heap->allocate_soft(n);
        if (!hp) return nullptr;
        g_sim_ptrs->push_back(hp);
        return std::malloc(n);
    };

    const size_t kFileBlocks = 256;
    std::vector<uint8_t> raw(kFileBlocks * BlockCache::kBlock);
    for (size_t i = 0; i < raw.size(); i++) raw[i] = uint8_t((i * 59 + 13) & 0xFF);
    std::mutex io;
    uint8_t buf[64];

    // 1. Exact PlagueRootLevel #8 state: ~188 MiB committed, ~98 MiB live, ~90 MiB idle TLSF pools,
    //    kernel_free = 47 MiB (< 48 MiB soft_reserve).
    {
        SimKernel::remaining = 320 * MiB;
        Heap<SimKernel> heap;
        std::vector<void*> pins;
        std::vector<void*> temps;
        for (int i = 0; i < 47; ++i) {
            pins.push_back(heap.allocate(1024 * 1024));
            pins.push_back(heap.allocate(1024 * 1024));
            temps.push_back(heap.allocate(1700 * 1024));
        }
        for (void* t : temps) heap.free(t);
        SimKernel::remaining = 47 * MiB;
        const size_t blocks_before = SimKernel::blocks.size();

        expect(heap.headroom(192 * MiB) == 0 && heap.soft_headroom(192 * MiB) >= 60 * MiB,
               "PlagueRootLevel #8 state: headroom() is 0 while soft_headroom() exposes >= 60 MiB reusable TLSF");

        std::vector<void*> sim_allocs;
        g_sim_heap = &heap;
        g_sim_ptrs = &sim_allocs;
        BlockCache::set_free_heap_probe(sim_probe);
        BlockCache::set_soft_alloc(sim_soft_alloc);

        size_t reads = 0;
        CountingFile file(raw, &reads);
        BlockCache cache(BlockCache::kPostStartupBlocks);  // 256 blocks (1 MiB)
        BlockCache::ReadAhead ra;
        expect(cache.read(1, file, raw.size(), 0, buf, sizeof buf, ra, io), "seed PlagueRootLevel cache");
        {
            BlockCache::ScopedBoost sb(cache, BlockCache::kSceneLoadBlocks);
            expect(cache.stats().capacity == BlockCache::kSceneLoadBlocks,
                   "PlagueRootLevel #8: BlockCache boosts cleanly to 2048 blocks (8 MiB) at 47 MiB kernel free");
            expect(BlockCache::band_cluster_blocks(cache.stats().capacity) == 8,
                   "PlagueRootLevel #8: boosted cache uses 32 KiB (8-block) clusters");
            expect(SimKernel::blocks.size() == blocks_before && SimKernel::remaining == 47 * MiB,
                   "PlagueRootLevel #8: boost allocated 0 kernel bytes (100% reused idle TLSF pools)");

            // Verify dense-band random reads cluster cleanly at 32 KiB.
            size_t band_reads = 0;
            CountingFile band_file(raw, &band_reads);
            BlockCache::ReadAhead bra;
            bool band_ok = true;
            for (size_t step = 0; step < kFileBlocks; step++) {
                const size_t blk = (step * 73) % kFileBlocks;
                const uint64_t off = uint64_t(blk) * BlockCache::kBlock + 128;
                band_ok = band_ok && cache.read(2, band_file, raw.size(), off, buf, sizeof buf, bra, io) &&
                          std::memcmp(buf, raw.data() + off, sizeof buf) == 0;
            }
            expect(band_ok && band_reads <= 40,
                   "PlagueRootLevel #8: dense-band reads complete in <= 40 clustered reads (no 8 KiB stall)");
        }
        expect(cache.stats().capacity == BlockCache::kPostStartupBlocks,
               "PlagueRootLevel #8: ScopedBoost restores 256-block baseline on exit");

        BlockCache::set_soft_alloc(nullptr);
        BlockCache::set_free_heap_probe(nullptr);
        g_sim_heap = nullptr;
        g_sim_ptrs = nullptr;
        for (void* p : sim_allocs) heap.free(p);
        for (void* p : pins) heap.free(p);
        expect(SimKernel::blocks.empty(), "PlagueRootLevel #8: all fake kernel blocks released cleanly");
    }

    // 2. Fragmented TLSF pools at 47 MiB kernel free: no pool has 1 MiB contiguous space.
    //    allocate_soft fails cleanly with 0 kernel emergency drain and existing 256 blocks stay intact.
    {
        SimKernel::remaining = 320 * MiB;
        Heap<SimKernel> heap;
        std::vector<void*> pins;
        for (int i = 0; i < 40; ++i) {
            pins.push_back(heap.allocate(1600 * 1024));
            pins.push_back(heap.allocate(1600 * 1024));
        }
        SimKernel::remaining = 47 * MiB;
        const size_t blocks_before = SimKernel::blocks.size();

        std::vector<void*> sim_allocs;
        g_sim_heap = &heap;
        g_sim_ptrs = &sim_allocs;
        BlockCache::set_free_heap_probe(sim_probe);
        BlockCache::set_soft_alloc(sim_soft_alloc);

        size_t reads = 0;
        CountingFile file(raw, &reads);
        BlockCache cache(BlockCache::kPostStartupBlocks);
        BlockCache::ReadAhead ra;
        for (size_t b = 0; b < kFileBlocks; b++) {
            const uint64_t off = b * BlockCache::kBlock + 32;
            expect(cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io), "seed fragmented cache");
        }
        {
            BlockCache::ScopedBoost sb(cache, BlockCache::kSceneLoadBlocks);
            expect(cache.stats().capacity == BlockCache::kPostStartupBlocks,
                   "fragmented 47 MiB pools: boost backs off to 256 blocks instead of dipping below soft_reserve");
            expect(SimKernel::blocks.size() == blocks_before && SimKernel::remaining == 47 * MiB,
                   "fragmented 47 MiB pools: 0 emergency kernel allocations");
        }
        const size_t reads_before = reads;
        bool intact = true;
        for (size_t b = 0; b < kFileBlocks; b++) {
            const uint64_t off = b * BlockCache::kBlock + 32;
            intact = intact && cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io) &&
                     std::memcmp(buf, raw.data() + off, sizeof buf) == 0;
        }
        expect(intact && reads == reads_before,
               "fragmented 47 MiB pools: all 256 cached blocks stay intact after backed-off boost");

        BlockCache::set_soft_alloc(nullptr);
        BlockCache::set_free_heap_probe(nullptr);
        g_sim_heap = nullptr;
        g_sim_ptrs = nullptr;
        for (void* p : sim_allocs) heap.free(p);
        for (void* p : pins) heap.free(p);
        expect(SimKernel::blocks.empty(), "fragmented pools: all fake kernel blocks released cleanly");
    }

    // 3. Mid-grow soft_alloc failure rollback + tier halving (2048 fails on 4th 1 MiB chunk ->
    //    rolls back 3 chunks and halves cleanly to 1024), strict soft_alloc vs alloc_mem separation,
    //    set_alloc_for_tests precedence, and cold/OOM-dropped arena soft boost.
    {
        static size_t soft_calls = 0;
        static size_t soft_chunk_calls = 0;
        static size_t fail_chunk_at = 0;
        static size_t test_alloc_calls = 0;
        auto scripted_soft = [](size_t n) -> void* {
            soft_calls++;
            if (n == BlockCache::kChunkBytes) {
                soft_chunk_calls++;
                if (fail_chunk_at && soft_chunk_calls == fail_chunk_at) return nullptr;
            }
            return std::malloc(n);
        };
        auto counting_test_alloc = [](size_t n) -> void* {
            test_alloc_calls++;
            return std::malloc(n);
        };

        size_t reads = 0;
        CountingFile file(raw, &reads);
        soft_calls = 0;
        soft_chunk_calls = 0;
        fail_chunk_at = 0;
        BlockCache::set_soft_alloc(scripted_soft);

        // Base ensure_arena_locked and explicit set_capacity do NOT use soft_alloc.
        BlockCache cache(BlockCache::kPostStartupBlocks);
        BlockCache::ReadAhead ra;
        for (size_t b = 0; b < kFileBlocks; b++) {
            const uint64_t off = b * BlockCache::kBlock + 16;
            expect(cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io), "seed soft separation cache");
        }
        expect(soft_calls == 0, "base arena init does not call soft_alloc");

        // Fail the 4th 1 MiB chunk of 2048 -> rolls back chunks 1..3 cleanly and halves to 1024 (3 chunks).
        fail_chunk_at = 4;
        {
            BlockCache::ScopedBoost sb(cache, BlockCache::kSceneLoadBlocks);
            expect(cache.stats().capacity == 1024 && cache.arena_bytes() == 1024 * BlockCache::kBlock,
                   "mid-grow soft_alloc failure on 2048 rolls back and halves cleanly to 1024 blocks");
            expect(soft_calls > 0, "boost growth used soft_alloc");
            soft_calls = 0;
        }
        expect(cache.stats().capacity == BlockCache::kPostStartupBlocks && soft_calls == 0,
               "boost shrink restores baseline using alloc_mem (not soft_alloc)");
        const size_t r0 = reads;
        bool intact = true;
        for (size_t b = 0; b < kFileBlocks; b++) {
            const uint64_t off = b * BlockCache::kBlock + 16;
            intact = intact && cache.read(1, file, raw.size(), off, buf, sizeof buf, ra, io) &&
                     std::memcmp(buf, raw.data() + off, sizeof buf) == 0;
        }
        expect(intact && reads == r0, "cached blocks stay intact across soft_alloc rollback, halve, and shrink");

        // set_alloc_for_tests takes precedence over set_soft_alloc.
        soft_calls = 0;
        test_alloc_calls = 0;
        fail_chunk_at = 0;
        BlockCache::set_alloc_for_tests(counting_test_alloc);
        {
            BlockCache::ScopedBoost sb(cache, 512);
            expect(cache.stats().capacity == 512 && test_alloc_calls > 0 && soft_calls == 0,
                   "set_alloc_for_tests takes precedence over set_soft_alloc");
        }
        BlockCache::set_alloc_for_tests(nullptr);

        // Cold/OOM-dropped arena (chunks_ == nullptr): soft boost honors soft_alloc immediately rather
        // than setting capacity_ = 2048 and later allocating 8 MiB via plain alloc_mem.
        cache.try_release_for_oom();
        cache.end_frame();
        expect(cache.arena_bytes() == 0, "OOM release dropped arena");
        auto fail_soft = [](size_t) -> void* { return nullptr; };
        BlockCache::set_soft_alloc(fail_soft);
        {
            BlockCache::ScopedBoost sb(cache, BlockCache::kSceneLoadBlocks);
            expect(cache.stats().capacity == BlockCache::kPostStartupBlocks && cache.arena_bytes() == 0,
                   "soft boost on cold/OOM-dropped arena refuses growth when soft_alloc fails");
        }
        expect(cache.read(1, file, raw.size(), 0, buf, sizeof buf, ra, io) &&
                   cache.arena_bytes() == BlockCache::kPostStartupBlocks * BlockCache::kBlock,
               "subsequent read after failed cold soft boost allocates only baseline 256 blocks");

        BlockCache::set_soft_alloc(nullptr);
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
#ifdef RADICAL_READ_ORDER_TRACE
    trace_ranges();
#endif
    random_and_large();
    interleaved_regions();
    dense_band_clustering();
    concurrent_dedup();
    shrink_and_scratch();
    frame_boost_and_miss_burst();
    sequential_scan();
    prefetch_read_ahead();
    chunked_arena_and_smooth_clustering();
    soft_alloc_and_vita_plague_restart();
    std::printf("serialize read cache: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
