// Unit tests for SerializedFile::read_range() / read_object() small-read buffering:
// - nearby/out-of-order small object reads coalesce into a single underlying IFile::read;
// - large reads bypass the buffer without evicting cached small-object metadata;
// - zero-length and out-of-range reads behave safely.
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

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
    CountingFile(std::vector<uint8_t> data, size_t* reads) : data_(std::move(data)), reads_(reads) {}
    uint64_t size() const override { return data_.size(); }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (reads_) (*reads_)++;
        if (offset > data_.size() || len > data_.size() - offset) return false;
        if (len) std::memcpy(dst, data_.data() + offset, len);
        return true;
    }

private:
    std::vector<uint8_t> data_;
    size_t* reads_ = nullptr;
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
std::vector<uint8_t> build_synthetic_file(size_t small_count, size_t small_size, size_t large_size,
                                          std::vector<uint64_t>& offsets) {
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

}  // namespace

int main() {
    const size_t kSmallCount = 500;
    const size_t kSmallSize = 200;       // 100 KiB total (< 256 KiB window)
    const size_t kLargeSize = 64 * 1024; // > 32 KiB bypass threshold
    std::vector<uint64_t> offsets;
    std::vector<uint8_t> bytes = build_synthetic_file(kSmallCount, kSmallSize, kLargeSize, offsets);

    size_t reads = 0;
    std::string err;
    auto sf = SerializedFile::open(std::make_unique<CountingFile>(bytes, &reads), "synthetic.assets", nullptr, &err);
    expect(sf != nullptr, ("open synthetic SerializedFile: " + err).c_str());
    if (!sf) return 1;

    // Reset read count after header/metadata parse.
    reads = 0;
    std::vector<uint8_t> buf;
    bool all_match = true;
    // Read in non-monotonic order (backwards & interleaved) across the 100 KiB span.
    for (size_t step = 0; step < kSmallCount; step++) {
        const size_t idx = (step * 73) % kSmallCount;
        const ObjectInfo* oi = sf->find(int64_t(idx + 1));
        if (!oi || !sf->read_object(*oi, buf) || buf.size() != kSmallSize ||
            std::memcmp(buf.data(), bytes.data() + offsets[idx], kSmallSize) != 0) {
            all_match = false;
            break;
        }
    }
    expect(all_match, "all 500 out-of-order small object reads returned exact bytes");
    expect(reads == 1, "500 small object reads within 256 KiB window coalesced into 1 IFile::read");

    // Large object bypasses cache without evicting the cached small-object window.
    const ObjectInfo* big = sf->find(int64_t(kSmallCount + 1));
    expect(big && sf->read_object(*big, buf) && buf.size() == kLargeSize &&
               std::memcmp(buf.data(), bytes.data() + offsets[kSmallCount], kLargeSize) == 0,
           "large object read bypasses cache and returns exact bytes");
    expect(reads == 2, "large object performed 1 direct IFile::read");

    const ObjectInfo* first = sf->find(1);
    expect(first && sf->read_object(*first, buf) &&
               std::memcmp(buf.data(), bytes.data() + offsets[0], kSmallSize) == 0,
           "small object read after large read still hits cache");
    expect(reads == 2, "large read did not evict small-object read cache");

    // Edge cases: zero-length and out-of-bounds reads.
    uint8_t dummy = 0;
    expect(sf->read_range(bytes.size(), &dummy, 0), "zero-length read at EOF succeeds");
    expect(!sf->read_range(bytes.size() + 1, &dummy, 0), "zero-length read past EOF fails");
    expect(!sf->read_range(bytes.size() - 4, &dummy, 8), "out-of-bounds read fails");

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

    // Shared bounded read cache across many SerializedFiles: memory stays <= 4 * 256 KiB.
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
        expect(active_slots <= 4, "shared read cache holds at most 4 active slots across 8 files");
        expect(shared_bytes.requested <= 4 * 256 * 1024, "shared read cache memory stays <= 1 MiB");
    }

    // Multiple non-overlapping windows of one large file stay resident in the 4-slot LRU pool
    // instead of thrashing a single per-file slot on interleaved region reads.
    {
        std::vector<uint64_t> large_offs;
        // 3500 * 200 B = ~700 KiB: spans >2 separate 256 KiB windows.
        std::vector<uint8_t> large_bytes = build_synthetic_file(3500, 200, 1024, large_offs);
        size_t lreads = 0;
        std::string lerr;
        auto lsf = SerializedFile::open(std::make_unique<CountingFile>(large_bytes, &lreads), "multi_region.assets",
                                        nullptr, &lerr);
        expect(lsf != nullptr, ("open multi-region file: " + lerr).c_str());
        if (lsf) {
            lreads = 0;
            const ObjectInfo* low = lsf->find(1);
            const ObjectInfo* mid = lsf->find(1700);
            const ObjectInfo* high = lsf->find(3400);
            bool ok = low && mid && high;
            for (int r = 0; r < 10 && ok; r++) {
                ok = lsf->read_object(*low, buf) && lsf->read_object(*mid, buf) && lsf->read_object(*high, buf);
            }
            expect(ok, "interleaved reads across 3 distant windows of one file succeed");
            expect(lreads <= 3, "3 distant windows of one file stay cached in LRU pool without thrashing");
        }
    }

    std::printf("serialize read cache: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
