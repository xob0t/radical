#include "serialize/bundle.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

#include "lz4.h"

namespace radical::serialize {

namespace {

// Immortal heap-allocated registry so Bundle::~Bundle() during static destruction (e.g. AssetDatabase)
// never touches a destroyed mutex or vector across translation units.
struct BundleRegistry {
    platform::Mutex mu;
    std::vector<Bundle*> open_bundles;
    int boost_depth = 0;
    size_t boost_budget = 0;
    bool frame_boost = false;
};

std::atomic<BundleRegistry*> g_bundle_registry_ptr{nullptr};

BundleRegistry& bundle_registry() {
    static BundleRegistry* reg = [] {
        auto* r = new BundleRegistry();
        g_bundle_registry_ptr.store(r, std::memory_order_release);
        return r;
    }();
    return *reg;
}

// Tracks the bundle currently locked on this thread so try_release_all_for_oom() avoids UB from
// recursive std::mutex::try_lock() on PC and can safely evict the calling bundle's own cache during
// quiescent buffer allocations (packed_.resize / buf.resize).
thread_local Bundle* t_locked_bundle = nullptr;
thread_local bool t_locked_bundle_evictable = false;
thread_local bool t_locked_bundle_resizing_packed = false;

size_t env_bundle_cache_bytes() {
    const char* e = std::getenv("RADICAL_BUNDLE_CACHE_MIB");
    if (!e || e[0] < '0' || e[0] > '9') return 0;
    char* end = nullptr;
    unsigned long long mib = std::strtoull(e, &end, 10);
    if (end == e || *end != '\0' || mib == 0) return 0;
    if (mib > 64) mib = 64;
    return static_cast<size_t>(mib) << 20;
}

enum : uint32_t {
    kCompressionMask = 0x3F,
    kBlocksInfoAtEnd = 0x80,
    kPaddingAtStart = 0x200,
};

bool fail(std::string* error, const char* msg) {
    if (error) *error = msg;
    return false;
}

std::string normalize_entry_path(const std::string& path) {
    std::string out;
    out.reserve(path.size());
    size_t i = 0;
    while (i < path.size() && (path[i] == '/' || path[i] == '\\')) ++i;
    for (; i < path.size(); ++i) {
        char c = path[i];
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        out.push_back(c);
    }
    return out;
}

std::string normalized_base_name(const std::string& norm) {
    size_t p = norm.find_last_of('/');
    return p == std::string::npos ? norm : norm.substr(p + 1);
}

bool decompress(uint32_t method, const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len, std::string* error) {
    switch (method) {
    case 0:
        if (src_len != dst_len) return fail(error, "uncompressed block size mismatch");
        if (dst_len > 0) std::memcpy(dst, src, dst_len);
        return true;
    case 2:
    case 3: {
        const long got = lz4_decompress(src, src_len, dst, dst_len);
        if (got < 0 || static_cast<size_t>(got) != dst_len) return fail(error, "bad LZ4 block");
        return true;
    }
    case 1: return fail(error, "LZMA-compressed bundles are not supported yet");
    default: return fail(error, "unknown bundle compression");
    }
}

class EntryFile : public IFile {
public:
    EntryFile(std::shared_ptr<Bundle> b, uint64_t offset, uint64_t size)
        : b_(std::move(b)), offset_(offset), size_(size) {}
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        return b_->read_stream(offset_ + offset, dst, len);
    }
    bool concurrent_reads() const override { return true; }
    bool self_cached() const override { return true; }

private:
    std::shared_ptr<Bundle> b_;
    uint64_t offset_, size_;
};

// liblz4's block decoder intentionally does not reject a 0 match offset (it zero-fills 4 bytes
// to appease MSan and continues when trailing literals exist). Walk only the compressed sequence
// headers (skipping literal payloads without reading them and never writing output) so both full
// and prefix decodes reject offset == 0 before entering liblz4.
bool lz4_has_zero_offset(const uint8_t* src, size_t src_len, bool partial, size_t target_len) {
    size_t ip = 0, op = 0;
    while (ip < src_len) {
        const uint8_t token = src[ip++];
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do {
                if (ip >= src_len) return false;
                b = src[ip++];
                if (lit > src_len - ip) return false;
                lit += b;
            } while (b == 255);
        }
        if (partial) {
            if (lit >= target_len - op) return false;
            op += lit;
        }
        if (lit > src_len - ip) return false;
        ip += lit;
        if (ip >= src_len) return false;
        if (src_len - ip < 2) return false;
        const uint16_t off = static_cast<uint16_t>(src[ip]) | static_cast<uint16_t>(src[ip + 1]) << 8;
        ip += 2;
        if (off == 0) return true;
        size_t match = (token & 15) + 4;
        if ((token & 15) == 15) {
            uint8_t b;
            do {
                if (ip >= src_len) return false;
                b = src[ip++];
                if (partial) {
                    if (match >= target_len - op) return false;
                    match += b;
                }
            } while (b == 255);
        }
        if (partial) {
            if (match >= target_len - op) return false;
            op += match;
        }
    }
    return false;
}

long lz4_decompress_fallback(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) {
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
        if (off >= match) {
            std::memcpy(dst + op, dst + op - off, match);
            op += match;
        } else {
            size_t rem = match;
            while (rem > 0) {
                size_t chunk = rem < off ? rem : off;
                std::memcpy(dst + op, dst + op - off, chunk);
                op += chunk;
                rem -= chunk;
            }
        }
    }
    return static_cast<long>(op);
}

long lz4_decompress_partial_fallback(const uint8_t* src, size_t src_len, uint8_t* dst, size_t target_len) {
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
                if (b > std::numeric_limits<size_t>::max() - lit) {
                    lit = std::numeric_limits<size_t>::max();
                } else {
                    lit += b;
                }
            } while (b == 255);
        }
        const size_t lit_take = lit < (target_len - op) ? lit : (target_len - op);
        if (lit_take > src_len - ip) return -1;
        std::memcpy(dst + op, src + ip, lit_take);
        op += lit_take;
        if (op >= target_len) break;
        if (lit > src_len - ip) return -1;
        ip += lit;
        if (ip >= src_len) break;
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
                if (b > std::numeric_limits<size_t>::max() - match) {
                    match = std::numeric_limits<size_t>::max();
                } else {
                    match += b;
                }
            } while (b == 255);
        }
        const size_t match_take = match < (target_len - op) ? match : (target_len - op);
        if (off >= match_take) {
            std::memcpy(dst + op, dst + op - off, match_take);
            op += match_take;
        } else {
            size_t rem = match_take;
            while (rem > 0) {
                size_t chunk = rem < off ? rem : off;
                std::memcpy(dst + op, dst + op - off, chunk);
                op += chunk;
                rem -= chunk;
            }
        }
    }
    return static_cast<long>(op);
}

}  // namespace

long lz4_decompress(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) {
    if (src_len == 0) return 0;
    if (!src || !dst) return -1;
    constexpr size_t kMaxLz4Int = static_cast<size_t>(std::numeric_limits<int>::max());
    if (src_len <= kMaxLz4Int && dst_len <= kMaxLz4Int) {
        if (lz4_has_zero_offset(src, src_len, /*partial=*/false, 0)) return -1;
        const int got = LZ4_decompress_safe(reinterpret_cast<const char*>(src), reinterpret_cast<char*>(dst),
                                            static_cast<int>(src_len), static_cast<int>(dst_len));
        if (got >= 0) return static_cast<long>(got);
    }
    return lz4_decompress_fallback(src, src_len, dst, dst_len);
}

long lz4_decompress_partial(const uint8_t* src, size_t src_len, uint8_t* dst, size_t target_len) {
    if (target_len == 0 || src_len == 0) return 0;
    if (!src || !dst) return -1;
    // Fast path via liblz4's LZ4_decompress_safe_partial. It stops as soon as `target_len` output
    // bytes are written, so unconsumed tail bytes (e.g. the unread portion of a final literal run
    // past `target_len`) are not validated; truncated prefixes needed to reach `target_len` still
    // fail with -1. If liblz4 stops short (e.g. a synthetic stream ending on a match without the
    // 5-byte end-of-block literal safety margin), fall back to the bounds-checked prefix decoder.
    constexpr size_t kMaxLz4Int = static_cast<size_t>(std::numeric_limits<int>::max());
    if (src_len <= kMaxLz4Int && target_len <= kMaxLz4Int) {
        if (lz4_has_zero_offset(src, src_len, /*partial=*/true, target_len)) return -1;
        const int got = LZ4_decompress_safe_partial(reinterpret_cast<const char*>(src), reinterpret_cast<char*>(dst),
                                                    static_cast<int>(src_len), static_cast<int>(target_len),
                                                    static_cast<int>(target_len));
        if (got == static_cast<int>(target_len)) return static_cast<long>(got);
    }
    return lz4_decompress_partial_fallback(src, src_len, dst, target_len);
}

Bundle::Bundle() {
    const size_t env_bytes = env_bundle_cache_bytes();
    if (env_bytes > 0) steady_budget_ = cache_budget_ = env_bytes;
    BundleRegistry& reg = bundle_registry();
    std::lock_guard<platform::Mutex> lk(reg.mu);
    if (reg.boost_depth > 0 && reg.boost_budget > cache_budget_) cache_budget_ = reg.boost_budget;
    reg.open_bundles.push_back(this);
}

Bundle::~Bundle() {
    BundleRegistry* reg = g_bundle_registry_ptr.load(std::memory_order_acquire);
    if (!reg) return;
    std::lock_guard<platform::Mutex> lk(reg->mu);
    auto it = std::find(reg->open_bundles.begin(), reg->open_bundles.end(), this);
    if (it != reg->open_bundles.end()) reg->open_bundles.erase(it);
}

void Bundle::apply_boost_budget(size_t boost_bytes) {
    std::lock_guard<platform::Mutex> lock(mutex_);
    if (boost_bytes > cache_budget_) cache_budget_ = boost_bytes;
}

void Bundle::restore_steady_budget() {
    std::lock_guard<platform::Mutex> lock(mutex_);
    cache_budget_ = steady_budget_;
    while (cache_lru_.size() > 1 && cache_bytes_ > cache_budget_) {
        CacheSlot& victim = cache_lru_.back();
        cache_bytes_ -= victim.data.size();
        cache_map_.erase(victim.index);
        cache_lru_.pop_back();
    }
    // Release any large coalesced compressed read scratch buffer once scene-load boost ends.
    if (packed_.capacity() > (256u << 10)) std::vector<uint8_t>().swap(packed_);
}

Bundle::ScopedBoost::ScopedBoost(size_t budget_bytes) : active_(true) {
    BundleRegistry& reg = bundle_registry();
    std::lock_guard<platform::Mutex> lk(reg.mu);
    ++reg.boost_depth;
    if (budget_bytes > reg.boost_budget) reg.boost_budget = budget_bytes;
    for (Bundle* b : reg.open_bundles) b->apply_boost_budget(reg.boost_budget);
}

Bundle::ScopedBoost::ScopedBoost(ScopedBoost&& o) noexcept : active_(o.active_) { o.active_ = false; }

Bundle::ScopedBoost& Bundle::ScopedBoost::operator=(ScopedBoost&& o) noexcept {
    if (this != &o) {
        if (active_) {
            ScopedBoost tmp;
            tmp.active_ = true;
            active_ = false;
        }
        active_ = o.active_;
        o.active_ = false;
    }
    return *this;
}

Bundle::ScopedBoost::~ScopedBoost() {
    if (!active_) return;
    BundleRegistry* reg = g_bundle_registry_ptr.load(std::memory_order_acquire);
    if (!reg) return;
    std::lock_guard<platform::Mutex> lk(reg->mu);
    if (--reg->boost_depth <= 0) {
        reg->boost_depth = 0;
        reg->boost_budget = 0;
        for (Bundle* b : reg->open_bundles) b->restore_steady_budget();
    }
}

Bundle::ScopedBoost Bundle::ScopedBoost::for_scene_load() {
    const size_t env_bytes = env_bundle_cache_bytes();
    return ScopedBoost(env_bytes > kSceneLoadCacheBytes ? env_bytes : kSceneLoadCacheBytes);
}

void Bundle::boost_for_frame() {
    const size_t env_bytes = env_bundle_cache_bytes();
    const size_t budget = env_bytes > kSceneLoadCacheBytes ? env_bytes : kSceneLoadCacheBytes;
    BundleRegistry& reg = bundle_registry();
    std::lock_guard<platform::Mutex> lk(reg.mu);
    if (reg.frame_boost) return;
    reg.frame_boost = true;
    ++reg.boost_depth;
    if (budget > reg.boost_budget) reg.boost_budget = budget;
    for (Bundle* b : reg.open_bundles) b->apply_boost_budget(reg.boost_budget);
}

void Bundle::end_frame_boost() {
    BundleRegistry* reg = g_bundle_registry_ptr.load(std::memory_order_acquire);
    if (!reg) return;
    std::lock_guard<platform::Mutex> lk(reg->mu);
    if (!reg->frame_boost) return;
    reg->frame_boost = false;
    if (--reg->boost_depth <= 0) {
        reg->boost_depth = 0;
        reg->boost_budget = 0;
        for (Bundle* b : reg->open_bundles) b->restore_steady_budget();
    }
}

size_t Bundle::try_release_all_for_oom() noexcept {
    BundleRegistry* reg = g_bundle_registry_ptr.load(std::memory_order_acquire);
    if (!reg || !reg->mu.try_lock()) return 0;
    size_t freed = 0;
    for (Bundle* b : reg->open_bundles) {
        const bool self_locked = (b == t_locked_bundle);
        if (self_locked) {
            if (!t_locked_bundle_evictable) continue;
        } else {
            if (!b->mutex_.try_lock()) continue;
        }
        freed += b->cache_bytes_;
        decltype(b->cache_map_)().swap(b->cache_map_);
        b->cache_lru_.clear();
        b->cache_bytes_ = 0;
        if (!self_locked || !t_locked_bundle_resizing_packed) {
            freed += b->packed_.capacity();
            std::vector<uint8_t>().swap(b->packed_);
        }
        // Drop boosted budget back to steady_budget_ so subsequent reads don't immediately re-inflate.
        if (b->cache_budget_ > b->steady_budget_) b->cache_budget_ = b->steady_budget_;
        if (!self_locked) b->mutex_.unlock();
    }
    reg->mu.unlock();
    return freed;
}

bool Bundle::is_bundle(IFile& file) {
    char sig[8];
    return file.size() >= 8 && file.read(0, sig, 8) && std::memcmp(sig, "UnityFS", 8) == 0;
}

std::shared_ptr<Bundle> Bundle::open(std::shared_ptr<IFile> file, std::string* error) {
    if (!file) { fail(error, "null bundle file"); return nullptr; }
    std::shared_ptr<Bundle> b(new Bundle());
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
    if (info_compressed > 0 && !f.read(info_at, packed.data(), packed.size())) {
        fail(error, "blocks info read failed");
        return nullptr;
    }
    if (!decompress(flags & kCompressionMask, packed.data(), packed.size(), info.data(), info.size(), error)) return nullptr;

    uint64_t data_at = (flags & kBlocksInfoAtEnd) ? r.pos() : info_at + info_compressed;
    if (flags & kPaddingAtStart) data_at = (data_at + 15) & ~uint64_t(15);

    ByteReader ir(info.data(), info.size(), true);
    ir.skip(16);  // hash
    int32_t nblocks = ir.i32();
    if (!ir.ok() || nblocks < 0 || static_cast<size_t>(nblocks) > ir.remaining() / 10) { fail(error, "bad block count"); return nullptr; }
    b->blocks_.reserve(static_cast<size_t>(nblocks));
    uint64_t file_off = data_at, stream_off = 0;
    constexpr uint32_t kMaxBlockUncompressed = 64u << 20;
    for (int32_t i = 0; i < nblocks; ++i) {
        Block blk;
        blk.uncompressed_size = ir.u32();
        blk.compressed_size = ir.u32();
        blk.flags = ir.u16();
        if (blk.uncompressed_size > kMaxBlockUncompressed || blk.compressed_size > f.size()) {
            fail(error, "block size out of range");
            return nullptr;
        }
        blk.file_offset = file_off;
        blk.stream_offset = stream_off;
        file_off += blk.compressed_size;
        stream_off += blk.uncompressed_size;
        b->blocks_.push_back(blk);
    }
    if (file_off > f.size()) { fail(error, "blocks run past end of file"); return nullptr; }
    b->stream_size_ = stream_off;
    int32_t nentries = ir.i32();
    if (!ir.ok() || nentries < 0 || static_cast<size_t>(nentries) > ir.remaining() / 21) { fail(error, "bad entry count"); return nullptr; }
    b->entries_.reserve(static_cast<size_t>(nentries));
    for (int32_t i = 0; i < nentries; ++i) {
        Entry e;
        e.offset = ir.u64();
        e.size = ir.u64();
        e.flags = ir.u32();
        ir.cstr(e.path);
        if (e.offset > stream_off || e.size > stream_off - e.offset) { fail(error, "entry out of range"); return nullptr; }
        const size_t idx = b->entries_.size();
        b->entries_.push_back(std::move(e));
        const std::string norm = normalize_entry_path(b->entries_.back().path);
        b->entry_by_path_.emplace(norm, idx);
        const std::string base = normalized_base_name(norm);
        if (!base.empty()) b->entry_by_base_.emplace(base, idx);
    }
    if (!ir.ok()) { fail(error, "truncated blocks info"); return nullptr; }
    return b;
}

const Bundle::Entry* Bundle::find_entry(const std::string& name) const {
    const std::string norm = normalize_entry_path(name);
    auto it = entry_by_path_.find(norm);
    if (it != entry_by_path_.end()) return &entries_[it->second];
    const std::string base = normalized_base_name(norm);
    it = entry_by_base_.find(base);
    if (it != entry_by_base_.end()) return &entries_[it->second];
    return nullptr;
}

bool Bundle::decompress_into_slot_locked(size_t index, const uint8_t* src, size_t src_len, uint32_t method,
                                         size_t need, std::vector<uint8_t>& buf) {
    (void)index;
    while (!cache_lru_.empty() && (need > cache_budget_ || cache_bytes_ > cache_budget_ - need)) {
        CacheSlot& victim = cache_lru_.back();
        cache_bytes_ -= victim.data.size();
        cache_map_.erase(victim.index);
        if (buf.empty() && victim.data.capacity() >= need &&
            need <= std::numeric_limits<size_t>::max() / 2 && victim.data.capacity() <= need * 2) {
            buf = std::move(victim.data);
        }
        cache_lru_.pop_back();
    }
    {
        struct EvictGuard {
            bool prev_evict, prev_packed;
            EvictGuard() : prev_evict(t_locked_bundle_evictable), prev_packed(t_locked_bundle_resizing_packed) {
                t_locked_bundle_evictable = true;
                t_locked_bundle_resizing_packed = true;  // packed_ holds compressed bytes we are about to decode
            }
            ~EvictGuard() {
                t_locked_bundle_evictable = prev_evict;
                t_locked_bundle_resizing_packed = prev_packed;
            }
        } eg;
        buf.resize(need);
    }
    return decompress(method, src, src_len, buf.data(), buf.size(), nullptr);
}

const std::vector<uint8_t>* Bundle::insert_slot_locked(size_t index, std::vector<uint8_t>&& buf) {
    auto existing = cache_map_.find(index);
    if (existing != cache_map_.end()) {
        if (existing->second != cache_lru_.begin()) cache_lru_.splice(cache_lru_.begin(), cache_lru_, existing->second);
        return &existing->second->data;
    }
    const size_t need = buf.size();
    while (!cache_lru_.empty() && (need > cache_budget_ || cache_bytes_ > cache_budget_ - need)) {
        CacheSlot& victim = cache_lru_.back();
        cache_bytes_ -= victim.data.size();
        cache_map_.erase(victim.index);
        cache_lru_.pop_back();
    }
    cache_lru_.push_front(CacheSlot{index, std::move(buf)});
    auto inserted = cache_lru_.begin();
    try {
        cache_map_.emplace(index, inserted);
    } catch (...) {
        cache_lru_.pop_front();
        throw;
    }
    cache_bytes_ += inserted->data.size();
    return &inserted->data;
}

const std::vector<uint8_t>* Bundle::load_block_locked(size_t index, size_t hint_end_block) {
    auto it = cache_map_.find(index);
    if (it != cache_map_.end()) {
        if (it->second != cache_lru_.begin()) cache_lru_.splice(cache_lru_.begin(), cache_lru_, it->second);
        return &it->second->data;
    }

    const size_t nblocks = blocks_.size();
    // Detect sequential access across up to kReadAheadStreams independent file regions inside the bundle
    // (e.g. level23 + sharedassets23 + resources.assets). Random seeks read only the single requested block.
    size_t match = kReadAheadStreams;
    for (size_t i = 0; i < kReadAheadStreams; ++i) {
        if (ra_streams_[i].run > 0 && ra_streams_[i].next_block == index) {
            match = i;
            break;
        }
    }
    size_t planned_blocks = 1;
    if (match < kReadAheadStreams) {
        planned_blocks = std::min<size_t>(size_t(ra_streams_[match].run) * 2, kMaxCoalesceBlocks);
        for (size_t i = match; i > 0; --i) ra_streams_[i] = ra_streams_[i - 1];
    } else {
        for (size_t i = kReadAheadStreams - 1; i > 0; --i) ra_streams_[i] = ra_streams_[i - 1];
    }
    const size_t req_blocks =
        (hint_end_block > index) ? std::min<size_t>(hint_end_block - index, kMaxCoalesceBlocks) : 1;
    // Allow speculative read-ahead past the caller's exact demand only when the cache budget is
    // large enough (e.g. 16 MiB scene-load boost) so small 2-4 MiB steady-state caches during
    // gameplay, texture prewarm, and shader decompression never suffer speculative over-reads.
    const bool allow_speculative = (cache_budget_ >= (8u << 20));
    const size_t target_blocks = allow_speculative ? std::max(planned_blocks, req_blocks) : req_blocks;

    // Coalesce contiguous compressed blocks into a single file_->read() syscall, bounded by compressed
    // scratch budget (1 MiB) and the decompressed LRU cache cap (cache_budget_/2 for exact demand
    // blocks, cache_budget_/8 for speculative read-ahead blocks so speculation never thrashes the LRU).
    const Block& first = blocks_[index];
    size_t count = 1;
    size_t total_compressed = first.compressed_size;
    size_t total_uncompressed = first.uncompressed_size;
    uint64_t next_file_off = first.file_offset + first.compressed_size;
    const size_t demand_uncomp_cap = cache_budget_ / 2;
    const size_t spec_uncomp_cap = cache_budget_ / 8;
    if (target_blocks > 1 && total_compressed <= kMaxCoalesceCompressedBytes &&
        total_uncompressed <= demand_uncomp_cap) {
        for (size_t k = 1; k < target_blocks && index + k < nblocks; ++k) {
            const Block& b = blocks_[index + k];
            if (b.uncompressed_size == 0) break;
            if (b.file_offset != next_file_off) break;
            if (cache_map_.find(index + k) != cache_map_.end()) break;
            if (b.compressed_size > kMaxCoalesceCompressedBytes - total_compressed) break;
            const size_t uncomp_cap = (k < req_blocks) ? demand_uncomp_cap : spec_uncomp_cap;
            if (total_uncompressed > uncomp_cap || b.uncompressed_size > uncomp_cap - total_uncompressed) break;
            total_compressed += b.compressed_size;
            total_uncompressed += b.uncompressed_size;
            next_file_off += b.compressed_size;
            count++;
        }
    }

    size_t after = index + count;
    while (after < nblocks && cache_map_.find(after) != cache_map_.end()) ++after;
    ra_streams_[0].next_block = after;
    ra_streams_[0].run = static_cast<uint32_t>(std::min<size_t>(std::max(count, planned_blocks), kMaxCoalesceBlocks));

    {
        struct EvictGuard {
            bool prev_evict, prev_packed;
            EvictGuard() : prev_evict(t_locked_bundle_evictable), prev_packed(t_locked_bundle_resizing_packed) {
                t_locked_bundle_evictable = true;
                t_locked_bundle_resizing_packed = true;
            }
            ~EvictGuard() {
                t_locked_bundle_evictable = prev_evict;
                t_locked_bundle_resizing_packed = prev_packed;
            }
        } eg;
        packed_.resize(total_compressed);
    }
    bool read_ok = (total_compressed == 0) || file_->read(first.file_offset, packed_.data(), total_compressed);
    if (!read_ok && count > 1) {
        // Fall back to reading only the requested block so a short tail never breaks a valid single-block read.
        count = 1;
        total_compressed = first.compressed_size;
        {
            struct EvictGuard {
                bool prev_evict, prev_packed;
                EvictGuard() : prev_evict(t_locked_bundle_evictable), prev_packed(t_locked_bundle_resizing_packed) {
                    t_locked_bundle_evictable = true;
                    t_locked_bundle_resizing_packed = true;
                }
                ~EvictGuard() {
                    t_locked_bundle_evictable = prev_evict;
                    t_locked_bundle_resizing_packed = prev_packed;
                }
            } eg;
            packed_.resize(total_compressed);
        }
        read_ok = (total_compressed == 0) || file_->read(first.file_offset, packed_.data(), total_compressed);
    }
    if (!read_ok) return nullptr;

    // Decode the requested block first so a bad speculative tail cannot affect correctness.
    std::vector<uint8_t> first_buf;
    if (!decompress_into_slot_locked(index, packed_.data(), first.compressed_size, first.flags & kCompressionMask,
                                     first.uncompressed_size, first_buf)) {
        return nullptr;
    }

    if (count > 1) {
        // Compute compressed byte offsets for each read-ahead block and insert in reverse order
        // (index+count-1 down to index+1) before inserting `index` at MRU front last.
        size_t comp_offsets[kMaxCoalesceBlocks];
        size_t pos = first.compressed_size;
        for (size_t k = 1; k < count; ++k) {
            comp_offsets[k] = pos;
            pos += blocks_[index + k].compressed_size;
        }
        for (size_t k = count - 1; k >= 1; --k) {
            const size_t bi = index + k;
            if (cache_map_.find(bi) != cache_map_.end()) continue;
            const Block& b = blocks_[bi];
            std::vector<uint8_t> ra_buf;
            if (!decompress_into_slot_locked(bi, packed_.data() + comp_offsets[k], b.compressed_size,
                                             b.flags & kCompressionMask, b.uncompressed_size, ra_buf)) {
                continue;
            }
            insert_slot_locked(bi, std::move(ra_buf));
        }
    }

    return insert_slot_locked(index, std::move(first_buf));
}

bool Bundle::read_stream(uint64_t offset, void* dst, size_t len) {
    if (offset > stream_size_ || len > stream_size_ - offset) return false;
    if (len == 0) return true;
    uint8_t* out = static_cast<uint8_t*>(dst);
    // Blocks are few (128 KB each for LZ4 bundles); a binary search keeps big bundles cheap.
    size_t lo = 0, hi = blocks_.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (blocks_[mid].stream_offset + blocks_[mid].uncompressed_size <= offset) lo = mid + 1;
        else hi = mid;
    }
    const uint64_t end_off = offset + len;
    size_t end_block = lo + 1;
    while (end_block < blocks_.size() && blocks_[end_block].stream_offset < end_off) ++end_block;
    std::lock_guard<platform::Mutex> lock(mutex_);
    struct LockOwnerGuard {
        Bundle* prev;
        explicit LockOwnerGuard(Bundle* self) : prev(t_locked_bundle) { t_locked_bundle = self; }
        ~LockOwnerGuard() { t_locked_bundle = prev; }
    } owner_guard(this);
    for (size_t i = lo; len > 0; ++i) {
        if (i >= blocks_.size()) return false;
        const Block& blk = blocks_[i];
        if (blk.uncompressed_size == 0) continue;
        // Rolling demand hint so multi-block reads spanning > kMaxCoalesceBlocks keep coalescing
        // every window even under small steady-state budgets where speculative read-ahead is off.
        const size_t hint_end = std::min(end_block, i + kMaxCoalesceBlocks);
        const std::vector<uint8_t>* data = load_block_locked(i, hint_end);
        if (!data) return false;
        uint64_t in = offset - blk.stream_offset;
        size_t n = static_cast<size_t>(blk.uncompressed_size - in);
        if (n > len) n = len;
        std::memcpy(out, data->data() + in, n);
        out += n;
        offset += n;
        len -= n;
    }
    return true;
}

std::unique_ptr<IFile> Bundle::open_entry(const Entry& e) {
    return std::unique_ptr<IFile>(new EntryFile(shared_from_this(), e.offset, e.size));
}

bool Bundle::compute_uncompressed_crc32(uint32_t& out_crc) {
    static const uint32_t* table = [] {
        static uint32_t t[256];
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int b = 0; b < 8; ++b) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    std::vector<uint8_t> buf(65536);
    uint64_t off = 0;
    while (off < stream_size_) {
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(buf.size(), stream_size_ - off));
        if (!read_stream(off, buf.data(), chunk)) return false;
        for (size_t i = 0; i < chunk; ++i) crc = table[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
        off += chunk;
    }
    out_crc = crc ^ 0xFFFFFFFFu;
    return true;
}

void Bundle::set_cache_budget(size_t max_bytes) {
    std::lock_guard<platform::Mutex> lock(mutex_);
    steady_budget_ = max_bytes;
    cache_budget_ = max_bytes;
    while (cache_lru_.size() > 1 && cache_bytes_ > cache_budget_) {
        CacheSlot& victim = cache_lru_.back();
        cache_bytes_ -= victim.data.size();
        cache_map_.erase(victim.index);
        cache_lru_.pop_back();
    }
}

size_t Bundle::cache_budget() const {
    std::lock_guard<platform::Mutex> lock(mutex_);
    return cache_budget_;
}

size_t Bundle::cache_bytes() const {
    std::lock_guard<platform::Mutex> lock(mutex_);
    return cache_bytes_;
}

size_t Bundle::cached_blocks() const {
    std::lock_guard<platform::Mutex> lock(mutex_);
    return cache_lru_.size();
}

HeapBytes Bundle::memory_bytes() const {
    HeapBytes h;
    h.add(sizeof(Bundle));
    h.add(string_heap_bytes(engine_version_));
    h.add(string_heap_bytes(revision_));
    h.add(vector_heap_bytes(blocks_));
    h.add(vector_heap_bytes(entries_));
    for (const Entry& e : entries_) h.add(string_heap_bytes(e.path));
    h.add(unordered_heap_bytes(entry_by_path_));
    for (const auto& kv : entry_by_path_) h.add(string_heap_bytes(kv.first));
    h.add(unordered_heap_bytes(entry_by_base_));
    for (const auto& kv : entry_by_base_) h.add(string_heap_bytes(kv.first));
    std::lock_guard<platform::Mutex> lock(mutex_);
    h.add(vector_heap_bytes(packed_));
    h.add(unordered_heap_bytes(cache_map_));
    for (const CacheSlot& slot : cache_lru_) {
        h.add(sizeof(void*) * 2 + sizeof(CacheSlot));
        h.add(vector_heap_bytes(slot.data));
    }
    return h;
}

}  // namespace radical::serialize
