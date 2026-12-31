#include "render/shader.h"
#include "core/mutex.h"
#include "core/env_switch.h"
#include "core/sha256.h"
#include "render/dxbc_scan.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <set>
#include <strings.h>
#include <unordered_set>

#include "assets/assets.h"
#include "core/log.h"
#include "core/object.h"
#include "core/platform.h"
#include "gfx/gpu_cost.h"
#include "gfx/gxm/shader_cache.h"
#include "render/material.h"
#include "render/program_source.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "player/first_use.h"
#include "render/texture_pack.h"
#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "serialize/program.h"
#include "serialize/value.h"

#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif

namespace radical::render {

void normalize_vector_param(CBParam& cp) {
    if (cp.matrix) return;
    cp.rows = std::max(cp.rows, cp.columns);
    cp.columns = 1;
}

void param_shape(const CBParam& cp, int& registers, int& width) {
    if (!cp.matrix) {
        registers = 1;
        width = std::clamp(cp.rows, 1, 4);
        return;
    }
    const int rows = cp.rows > 0 ? std::min(cp.rows, 4) : 4, columns = cp.columns > 0 ? std::min(cp.columns, 4) : 4;
    registers = cp.row_major ? rows : columns;
    width = cp.row_major ? columns : rows;
}

int param_bytes(const CBParam& cp) {
    int registers, width;
    param_shape(cp, registers, width);
    return (std::max(1, cp.array_size) * registers - 1) * 16 + width * 4;
}

void pack_param(const CBParam& cp, const float* src, size_t elements, uint8_t* dst, size_t room) {
    int registers, width;
    param_shape(cp, registers, width);
    const bool integer = cp.type == 1 || cp.type == 2 || cp.type == 5;
    const size_t per = cp.matrix ? 16 : 4;
    for (size_t e = 0; e < elements; e++)
        for (int k = 0; k < registers; k++)
            for (int j = 0; j < width; j++) {
                const size_t at = ((e * size_t(registers) + size_t(k)) * 4 + size_t(j)) * 4;
                if (at + 4 > room) return;
                // A register holds a column (column_major: its components are rows) or a row (row_major).
                const float f = !cp.matrix ? src[e * per + size_t(j)]
                                : cp.row_major ? src[e * per + size_t(j) * 4 + size_t(k)]
                                               : src[e * per + size_t(k) * 4 + size_t(j)];
                if (integer) {
                    const int32_t i = int32_t(f);
                    std::memcpy(dst + at, &i, 4);
                } else {
                    std::memcpy(dst + at, &f, 4);
                }
            }
}

namespace {

using serialize::TypeTree;
using serialize::Value;

// A cursor into a walker value tree.
struct V {
    const TypeTree* t = nullptr;
    const Value* v = nullptr;
    explicit operator bool() const { return v != nullptr; }
    V operator[](const char* name) const {
        if (!v || v->kind != Value::Kind::Object) return {t, nullptr};
        return {t, v->field(*t, name)};
    }
    size_t size() const { return v && v->kind == Value::Kind::Array ? v->items.size() : 0; }
    V at(size_t i) const { return i < size() ? V{t, &v->items[i]} : V{t, nullptr}; }
    int64_t i(int64_t def = 0) const {
        if (!v) return def;
        switch (v->kind) {
            case Value::Kind::Int: return v->i;
            case Value::Kind::UInt: return int64_t(v->u);
            case Value::Kind::Float: return int64_t(v->f);
            case Value::Kind::Bool: return v->b;
            default: return def;
        }
    }
    double f(double def = 0) const {
        if (!v) return def;
        switch (v->kind) {
            case Value::Kind::Int: return double(v->i);
            case Value::Kind::UInt: return double(v->u);
            case Value::Kind::Float: return v->f;
            case Value::Kind::Bool: return v->b;
            default: return def;
        }
    }
    std::string s() const {
        return v && (v->kind == Value::Kind::String || v->kind == Value::Kind::Bytes) ? v->s : std::string();
    }
};

// Little-endian reader over a decompressed blob entry.
struct Reader {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;
    bool ok = true;
    int32_t i32() {
        if (pos + 4 > n) {
            ok = false;
            return 0;
        }
        int32_t v;
        std::memcpy(&v, p + pos, 4);
        pos += 4;
        return v;
    }
    std::string str() {
        int32_t len = i32();
        if (len < 0 || pos + size_t(len) > n) {
            ok = false;
            return std::string();
        }
        std::string s(reinterpret_cast<const char*>(p + pos), size_t(len));
        pos += size_t(len);
        align();
        return s;
    }
    void align() { pos = (pos + 3) & ~size_t(3); }
};

std::map<std::string, std::string> read_tags(V tags_map) {
    std::map<std::string, std::string> out;
    V tags = tags_map["tags"];
    for (size_t i = 0; i < tags.size(); i++) out[tags.at(i)["first"].s()] = tags.at(i)["second"].s();
    return out;
}

StateValue state_value(V sv) {
    StateValue out;
    out.value = float(sv["val"].f());
    std::string name = sv["name"].s();
    if (!name.empty() && name != "<noninit>") out.prop = property_id(name);
    return out;
}

int parse_queue(const std::string& q) {
    std::string base = q, rest;
    size_t sign = q.find_first_of("+-");
    if (sign != std::string::npos) {
        base = q.substr(0, sign);
        rest = q.substr(sign);
    }
    while (!base.empty() && base.back() == ' ') base.pop_back();
    std::string lower;
    for (char c : base) lower += char(std::tolower((unsigned char)c));
    int v = 2000;
    if (lower == "background") v = 1000;
    else if (lower == "geometry") v = 2000;
    else if (lower == "alphatest") v = 2450;
    else if (lower == "transparent") v = 3000;
    else if (lower == "overlay") v = 4000;
    else if (!lower.empty() && std::isdigit((unsigned char)lower[0])) return std::atoi(lower.c_str());
    if (!rest.empty()) v += std::atoi(rest.c_str());
    return v;
}

const std::string* find_tag(const std::map<std::string, std::string>& tags, const char* key) {
    for (auto& p : tags)
        if (strcasecmp(p.first.c_str(), key) == 0) return &p.second;
    return nullptr;
}

bool is_d3d11_type(int type, gfx::Stage stage) {
    // ShaderGpuProgramType: DX11VertexSM40 15, DX11VertexSM50 16, DX11PixelSM40 17, DX11PixelSM50 18.
    return stage == gfx::Stage::Vertex ? (type == 15 || type == 16) : (type == 17 || type == 18);
}

}  // namespace

struct ShaderBlob;

namespace {

// Bounded frame-scoped cache of decompressed shader segments shared across variants materialized
// during gameplay rendering (when g_warmup_keep_blob_cache is false) or large segments that exceed
// the per-blob warmup cap. Cleared at end of frame via release_frame_shader_cache() so steady-state
// RAM stays zero. Entries store shared_ptr<vector<uint8_t>> so callers can pin a returned buffer
// safely across nested lookups, evictions, or end-of-frame clears.
struct FrameSegmentCache {
    static constexpr size_t kDefaultMaxEntries = 4;
#ifdef __vita__
    static constexpr size_t kDefaultBudgetBytes = 8 * 1024 * 1024;
    static constexpr size_t kDefaultMinFreeCHeapBytes = 12 * 1024 * 1024;
#else
    static constexpr size_t kDefaultBudgetBytes = 16 * 1024 * 1024;
    static constexpr size_t kDefaultMinFreeCHeapBytes = 0;
#endif
    struct Slot {
        const ShaderBlob* blob = nullptr;
        int seg = -1;
        std::shared_ptr<std::vector<uint8_t>> data;
        uint64_t last_use = 0;
    };
    struct Plan {
        bool cache = false;
        size_t target_len = 0;
    };

    platform::Mutex mu;
    std::vector<Slot> slots;
    size_t total_bytes = 0;
    size_t budget_bytes = kDefaultBudgetBytes;
    size_t max_entries = kDefaultMaxEntries;
    int64_t (*c_heap_probe)() = nullptr;
    size_t min_free_c_heap = kDefaultMinFreeCHeapBytes;
    uint64_t clock = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t evictions = 0;
    uint64_t prefix_fallbacks = 0;

    int64_t probe_free_c_heap_locked() const {
        if (c_heap_probe) return c_heap_probe();
#ifdef __vita__
        return platform::c_heap_free_bytes();
#else
        return -1;
#endif
    }

    size_t evictable_bytes_locked() const {
        size_t sum = 0;
        for (const Slot& s : slots) {
            if (s.data && s.data.use_count() == 1) sum += s.data->size();
        }
        return sum;
    }

    // Checks whether allocating `alloc_bytes` + `comp_scratch_bytes` (after evicting unpinned
    // slots) preserves `min_free_c_heap` and fits within `budget_bytes`. Pinned slots
    // (`use_count() > 1`) stay resident in C-heap even if evicted from `slots`, so only unpinned
    // (`use_count() == 1`) slots count toward reclaimable headroom.
    bool can_admit_locked(size_t alloc_bytes, size_t comp_scratch_bytes, int64_t free_heap,
                          size_t evictable_bytes) const {
        if (max_entries == 0 || alloc_bytes == 0 || alloc_bytes > budget_bytes) return false;
        if (free_heap >= 0 && min_free_c_heap > 0) {
            const uint64_t available = uint64_t(free_heap) + uint64_t(evictable_bytes);
            const uint64_t required =
                uint64_t(min_free_c_heap) + uint64_t(alloc_bytes) + uint64_t(comp_scratch_bytes);
            if (available < required) return false;
        }
        return true;
    }

    // Evicts slots BEFORE allocating the new output buffer, preferring LRU unpinned slots first
    // so real C-heap bytes are reclaimed ahead of the allocation.
    size_t evict_one_locked(bool unpinned_only, size_t& freed_c_heap_bytes) {
        size_t victim = slots.size();
        for (size_t i = 0; i < slots.size(); ++i) {
            const bool unpinned = slots[i].data && slots[i].data.use_count() == 1;
            if (unpinned_only && !unpinned) continue;
            if (victim == slots.size() || slots[i].last_use < slots[victim].last_use) victim = i;
        }
        if (victim == slots.size()) return 0;
        const size_t sz = slots[victim].data ? slots[victim].data->size() : 0;
        const bool unpinned = slots[victim].data && slots[victim].data.use_count() == 1;
        total_bytes -= sz;
        slots.erase(slots.begin() + ptrdiff_t(victim));
        evictions++;
        if (unpinned) freed_c_heap_bytes += sz;
        return sz;
    }

    void evict_for_allocation_locked(const ShaderBlob* blob, int seg, size_t alloc_bytes,
                                     size_t comp_scratch_bytes, int64_t free_heap) {
        size_t freed_c_heap = 0;
        // Drop any stale prefix entry for the same (blob, seg) first.
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].blob == blob && slots[i].seg == seg) {
                const size_t sz = slots[i].data ? slots[i].data->size() : 0;
                const bool unpinned = slots[i].data && slots[i].data.use_count() == 1;
                total_bytes -= sz;
                slots.erase(slots.begin() + ptrdiff_t(i));
                if (unpinned) freed_c_heap += sz;
                break;
            }
        }
        auto needs_c_heap = [&]() -> bool {
            if (free_heap < 0 || min_free_c_heap == 0) return false;
            const uint64_t avail = uint64_t(free_heap) + uint64_t(freed_c_heap);
            const uint64_t req =
                uint64_t(min_free_c_heap) + uint64_t(alloc_bytes) + uint64_t(comp_scratch_bytes);
            return avail < req;
        };
        // First evict LRU unpinned slots until both C-heap reserve and cache budget/entry caps are met.
        while (!slots.empty() &&
               (slots.size() >= max_entries || total_bytes + alloc_bytes > budget_bytes || needs_c_heap())) {
            if (evict_one_locked(/*unpinned_only=*/true, freed_c_heap) == 0) break;
        }
        // If only cache slot/budget caps remain (C-heap reserve is already satisfied), evict LRU pinned
        // entries from the cache table; callers' shared_ptr pins keep those buffers safely alive.
        while (!slots.empty() && (slots.size() >= max_entries || total_bytes + alloc_bytes > budget_bytes)) {
            if (evict_one_locked(/*unpinned_only=*/false, freed_c_heap) == 0) break;
        }
    }

    std::shared_ptr<std::vector<uint8_t>> lookup(const ShaderBlob* blob, int seg, size_t need_end) {
        std::lock_guard<platform::Mutex> lk(mu);
        for (Slot& s : slots) {
            if (s.blob == blob && s.seg == seg) {
                if (s.data && s.data->size() >= need_end) {
                    s.last_use = ++clock;
                    hits++;
                    return s.data;
                }
                break;
            }
        }
        misses++;
        return nullptr;
    }

    // Chooses between cached full-segment promotion, cached prefix decode, or uncached scratch
    // decode while preserving `min_free_c_heap` across `target + comp_scratch_bytes`, and evicts
    // unpinned entries BEFORE the caller allocates its output buffer.
    Plan prepare(const ShaderBlob* blob, int seg, size_t full_len, size_t need_end, bool partial,
                 size_t comp_scratch_bytes) {
        std::lock_guard<platform::Mutex> lk(mu);
        const int64_t free_heap = probe_free_c_heap_locked();
        const size_t evictable = evictable_bytes_locked();
        if (can_admit_locked(full_len, comp_scratch_bytes, free_heap, evictable)) {
            evict_for_allocation_locked(blob, seg, full_len, comp_scratch_bytes, free_heap);
            return {true, full_len};
        }
        if (partial && need_end < full_len) {
            prefix_fallbacks++;
            if (can_admit_locked(need_end, comp_scratch_bytes, free_heap, evictable)) {
                evict_for_allocation_locked(blob, seg, need_end, comp_scratch_bytes, free_heap);
                return {true, need_end};
            }
        }
        const size_t fallback_target = partial ? need_end : full_len;
        if (free_heap >= 0 && min_free_c_heap > 0) {
            // Reclaim unpinned cache entries to maximize C-heap headroom even for uncached scratch decode.
            size_t freed_c_heap = 0;
            while (!slots.empty()) {
                const uint64_t avail = uint64_t(free_heap) + uint64_t(freed_c_heap);
                const uint64_t req =
                    uint64_t(min_free_c_heap) + uint64_t(fallback_target) + uint64_t(comp_scratch_bytes);
                if (avail >= req) break;
                if (evict_one_locked(/*unpinned_only=*/true, freed_c_heap) == 0) break;
            }
        }
        return {false, fallback_target};
    }

    void insert(const ShaderBlob* blob, int seg, const std::shared_ptr<std::vector<uint8_t>>& data) {
        if (!blob || !data || data->empty()) return;
        const size_t bytes = data->size();
        std::lock_guard<platform::Mutex> lk(mu);
        if (max_entries == 0 || bytes > budget_bytes) return;
        const int64_t free_heap = probe_free_c_heap_locked();
        // `data` is already allocated, so verify current free C-heap still preserves `min_free_c_heap`
        // (after evicting any unpinned slots if needed).
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].blob == blob && slots[i].seg == seg) {
                total_bytes -= slots[i].data ? slots[i].data->size() : 0;
                slots.erase(slots.begin() + ptrdiff_t(i));
                break;
            }
        }
        size_t freed_c_heap = 0;
        if (free_heap >= 0 && min_free_c_heap > 0) {
            while (!slots.empty() && uint64_t(free_heap) + uint64_t(freed_c_heap) < uint64_t(min_free_c_heap)) {
                if (evict_one_locked(/*unpinned_only=*/true, freed_c_heap) == 0) break;
            }
            if (uint64_t(free_heap) + uint64_t(freed_c_heap) < uint64_t(min_free_c_heap)) return;
        }
        while (!slots.empty() && (slots.size() >= max_entries || total_bytes + bytes > budget_bytes)) {
            if (evict_one_locked(/*unpinned_only=*/true, freed_c_heap) == 0 &&
                evict_one_locked(/*unpinned_only=*/false, freed_c_heap) == 0) {
                break;
            }
        }
        if (slots.size() < max_entries && total_bytes + bytes <= budget_bytes) {
            slots.push_back({blob, seg, data, ++clock});
            total_bytes += bytes;
        }
    }

    void erase_blob(const ShaderBlob* blob) {
        if (!blob) return;
        std::lock_guard<platform::Mutex> lk(mu);
        for (size_t i = 0; i < slots.size();) {
            if (slots[i].blob == blob) {
                total_bytes -= slots[i].data ? slots[i].data->size() : 0;
                slots.erase(slots.begin() + ptrdiff_t(i));
            } else {
                ++i;
            }
        }
    }

    void clear() {
        std::lock_guard<platform::Mutex> lk(mu);
        slots.clear();
        total_bytes = 0;
    }
};

FrameSegmentCache& frame_segment_cache() {
    static FrameSegmentCache* c = new FrameSegmentCache();
    return *c;
}

}  // namespace

struct ShaderBlob {
    struct CompressedSeg {
        std::vector<uint8_t> data;  // populated in memory, or empty when read on demand from `file`
        uint64_t file_offset = 0;   // absolute file offset when `file != nullptr`
        uint32_t compressed_len = 0;
        uint32_t decompressed_len = 0;
    };
    struct Entry {
        int32_t offset, length, segment;
    };
    // Only the D3D11 platform's LZ4-compressed segments are kept (or referenced on disk via `file`);
    // at most one decompressed segment (or its prefix) is cached during scene-load warm-up and released
    // before the next shader. Gameplay rendering uses the bounded FrameSegmentCache cleared at frame end.
    serialize::SerializedFile* file = nullptr;
    std::vector<CompressedSeg> compressed;
    mutable bool entries_loaded = false;
    mutable bool entries_ok = false;
    mutable std::vector<Entry> entries;
    mutable int cached_seg = -1;
    mutable std::vector<uint8_t> cached_data;

    ~ShaderBlob() { frame_segment_cache().erase_blob(this); }

    bool read_compressed_seg(size_t seg, std::vector<uint8_t>& tmp, const uint8_t*& ptr, size_t& len) const {
        if (seg >= compressed.size()) return false;
        const CompressedSeg& cs = compressed[seg];
        if (!cs.data.empty()) {
            ptr = cs.data.data();
            len = cs.data.size();
            return true;
        }
        if (!file || cs.compressed_len == 0) return false;
        tmp.resize(cs.compressed_len);
        if (!file->read_range(cs.file_offset, tmp.data(), tmp.size())) return false;
        ptr = tmp.data();
        len = tmp.size();
        return true;
    }

    bool decompress_segment_prefix(size_t seg, size_t target_len, std::vector<uint8_t>& out) const {
        if (seg >= compressed.size()) return false;
        const CompressedSeg& cs = compressed[seg];
        const size_t want = std::min(target_len, size_t(cs.decompressed_len));
        std::vector<uint8_t> file_tmp;
        const uint8_t* src = nullptr;
        size_t src_len = 0;
        if (!read_compressed_seg(seg, file_tmp, src, src_len)) return false;
        out.resize(want);
        if (want == 0) return true;
        if (want == size_t(cs.decompressed_len)) {
            long got = serialize::lz4_decompress(src, src_len, out.data(), want);
            return got == long(want);
        }
        long got = serialize::lz4_decompress_partial(src, src_len, out.data(), want);
        return got == long(want);
    }

    bool ensure_entries() const {
        if (entries_loaded) return entries_ok;
        entries_loaded = true;
        entries_ok = false;
        if (compressed.empty()) return false;
        const size_t seg0_len = compressed[0].decompressed_len;
        if (seg0_len < 4) return false;
        // Read compressed segment 0 once, then prefix-decompress only the header and entry table
        // (4 + count * 12 bytes) instead of the whole segment 0, which can exceed 12-20 MiB on large shaders.
        std::vector<uint8_t> comp_tmp;
        const uint8_t* src = nullptr;
        size_t src_len = 0;
        if (!read_compressed_seg(0, comp_tmp, src, src_len)) return false;
        uint8_t hdr[4];
        const long hdr_got = (seg0_len == 4)
                                 ? serialize::lz4_decompress(src, src_len, hdr, 4)
                                 : serialize::lz4_decompress_partial(src, src_len, hdr, 4);
        if (hdr_got != 4) return false;
        Reader hr{hdr, 4};
        const int32_t count = hr.i32();
        constexpr int32_t kMaxEntries = 1 << 20;
        if (!hr.ok || count < 0 || count > kMaxEntries || uint64_t(count) > (uint64_t(seg0_len) - 4) / 12) return false;
        const size_t table_bytes = 4 + size_t(count) * 12;
        std::vector<uint8_t> tbl(table_bytes);
        const long tbl_got = (table_bytes == seg0_len)
                                 ? serialize::lz4_decompress(src, src_len, tbl.data(), table_bytes)
                                 : serialize::lz4_decompress_partial(src, src_len, tbl.data(), table_bytes);
        std::vector<uint8_t>().swap(comp_tmp);
        if (tbl_got != long(table_bytes)) return false;
        Reader r{tbl.data() + 4, tbl.size() - 4};
        entries.reserve(size_t(count));
        for (int32_t i = 0; i < count && r.ok; i++) {
            Entry e;
            e.offset = r.i32();
            e.length = r.i32();
            e.segment = r.i32();
            entries.push_back(e);
        }
        entries_ok = r.ok;
        return entries_ok;
    }

    int entry_segment(size_t i) const {
        if (!ensure_entries() || i >= entries.size()) return -1;
        const int32_t s = entries[i].segment;
        return (s >= 0 && size_t(s) < compressed.size()) ? int(s) : -1;
    }

    size_t entry_end(size_t i) const {
        if (!ensure_entries() || i >= entries.size()) return 0;
        const Entry& e = entries[i];
        if (e.offset < 0 || e.length < 0) return 0;
        return size_t(e.offset) + size_t(e.length);
    }

    bool slice_from_segment(size_t i, const std::vector<uint8_t>& seg_buf, const uint8_t*& p, size_t& n) const {
        if (!ensure_entries() || i >= entries.size()) return false;
        const Entry& e = entries[i];
        if (e.offset < 0 || e.length < 0 || size_t(e.offset) + size_t(e.length) > seg_buf.size()) return false;
        p = seg_buf.data() + e.offset;
        n = size_t(e.length);
        return true;
    }

    bool entry(size_t i, bool keep_cache, std::vector<uint8_t>& scratch,
               std::shared_ptr<const std::vector<uint8_t>>& pin_out, const uint8_t*& p, size_t& n, int& seg_out,
               const std::vector<uint8_t>*& buf_out, bool partial = false, size_t min_prefix = 0) const {
        seg_out = entry_segment(i);
        buf_out = nullptr;
        pin_out.reset();
        if (seg_out < 0) return false;
        const size_t s = size_t(seg_out);
        const Entry& e = entries[i];
        if (e.offset < 0 || e.length < 0) return false;
        const size_t need_end = std::max(min_prefix, size_t(e.offset) + size_t(e.length));
        const size_t full_len = size_t(compressed[s].decompressed_len);
        if (need_end > full_len) return false;
        constexpr size_t kFullSegmentThreshold = 512 * 1024;
        const size_t cache_target = (!partial || full_len <= kFullSegmentThreshold) ? full_len : need_end;
#ifdef __vita__
        // Avoid retaining multi-MiB decompressed prefixes/segments across warmup variants on Vita.
        const bool allow_cache = keep_cache && cache_target <= 2 * 1024 * 1024;
#else
        const bool allow_cache = keep_cache;
#endif
        if (cached_seg == seg_out && cached_data.size() >= need_end) {
            buf_out = &cached_data;
        } else if (allow_cache) {
            if (!decompress_segment_prefix(s, cache_target, cached_data)) {
                release_cache();
                return false;
            }
            cached_seg = seg_out;
            buf_out = &cached_data;
        } else {
            // Bounded frame-scoped cache: avoids re-decompressing the same shader segment across
            // multiple unwarmed variants in one frame (e.g. first-visit room switches).
            FrameSegmentCache& fcache = frame_segment_cache();
            if (auto hit = fcache.lookup(this, seg_out, need_end)) {
                pin_out = std::move(hit);
                buf_out = pin_out.get();
            } else {
                const size_t comp_scratch_bytes =
                    compressed[s].data.empty() ? size_t(compressed[s].compressed_len) : 0;
                const FrameSegmentCache::Plan plan =
                    fcache.prepare(this, seg_out, full_len, need_end, partial, comp_scratch_bytes);
                if (plan.cache) {
                    auto buf = std::make_shared<std::vector<uint8_t>>();
                    if (!decompress_segment_prefix(s, plan.target_len, *buf)) return false;
                    fcache.insert(this, seg_out, buf);
                    pin_out = std::move(buf);
                    buf_out = pin_out.get();
                } else {
                    if (!decompress_segment_prefix(s, plan.target_len, scratch)) return false;
                    buf_out = &scratch;
                }
            }
        }
        return slice_from_segment(i, *buf_out, p, n);
    }

    void release_cache() const {
        cached_seg = -1;
        std::vector<uint8_t>().swap(cached_data);
    }
};

struct SubProgBinaryLayout {
    bool valid = false;
    bool has_shader_requirements = false;
    uint8_t gpu_type_size = 1;  // 1 or 4
    bool gpu_type_aligned = true;
    bool elem_aligned = false;
    bool param_indices_u32 = true;
};

struct StageProgram::LazyTable {
    struct CompactEntry {
        int32_t blob_index = -1;
        uint32_t kw_offset = 0;
        uint16_t kw_count = 0;
        int8_t gpu_program_type = 0;
    };
    std::vector<uint8_t> raw_subprogs;
    std::vector<uint8_t> raw_param_indices;
    // Compact flat variant table used for Unity 2019/2020 m_SubPrograms (inline params) so all
    // variants stay in ~12 bytes each instead of eagerly allocating thousands of ProgramVariants.
    std::vector<CompactEntry> compact_entries;
    std::vector<uint16_t> compact_kws;
    bool inline_params = false;
    SubProgBinaryLayout layout;
    bool big_endian = false;
    bool has_d3d11 = false;
    std::shared_ptr<const ShaderBlob> blob;
    std::shared_ptr<const StageCommonParams> common;
    gfx::Stage stage = gfx::Stage::Vertex;
    std::string shader;
    int pass = 0;
    bool pass_straight_alpha = false;
    bool pass_is_prepass_final = false;

    mutable platform::Mutex lock;
    mutable std::deque<ProgramVariant> materialized;
    mutable std::unordered_map<uint64_t, size_t> by_slot;
};

bool StageProgram::empty() const { return variants.empty() && (!lazy || !lazy->has_d3d11); }

struct StageCommonParams {
    std::vector<CBLayout> cbs;
    std::vector<std::pair<std::string, int>> cb_bindings;
    std::vector<TexBinding> textures;
    std::vector<InlineSampler> samplers;
};

namespace {

bool g_warmup_keep_blob_cache = false;
bool g_warm_no_cg_too = false;  // warm_variant: with only_if_precompiled, also a variant that has no Cg program
std::vector<std::shared_ptr<const ShaderBlob>>* g_warmup_blobs = nullptr;
size_t* g_warmup_materialized = nullptr;
size_t* g_warmup_peak_cache = nullptr;

bool read_blob(V root, int platform_index, ShaderBlob& out) {
    const std::string& compressed = root["compressedBlob"].v ? root["compressedBlob"].v->s : std::string();
    V offs = root["offsets"].at(size_t(platform_index));
    V clens = root["compressedLengths"].at(size_t(platform_index));
    V dlens = root["decompressedLengths"].at(size_t(platform_index));
    // Before 2019.3 these are flat arrays (one segment per platform).
    size_t segs = offs.size() ? offs.size() : 1;
    out.compressed.reserve(segs);
    for (size_t s = 0; s < segs; s++) {
        uint64_t off = uint64_t(offs.size() ? offs.at(s).i() : offs.i());
        uint64_t cl = uint64_t(clens.size() ? clens.at(s).i() : clens.i());
        uint64_t dl = uint64_t(dlens.size() ? dlens.at(s).i() : dlens.i());
        if (off + cl > compressed.size()) return false;
        ShaderBlob::CompressedSeg cs;
        cs.data.assign(reinterpret_cast<const uint8_t*>(compressed.data()) + off,
                       reinterpret_cast<const uint8_t*>(compressed.data()) + off + cl);
        cs.compressed_len = uint32_t(cl);
        cs.decompressed_len = uint32_t(dl);
        out.compressed.push_back(std::move(cs));
    }
    if (out.compressed.empty()) return false;
    return out.ensure_entries();
}

// A Unity 2020 subprogram has separate global and local keyword lists. Later entries have one.
int32_t read_code_size(Reader& r, bool inline_params) {
    for (int k = 0; k < 6; k++) r.i32();  // version, program type and statistics
    for (int list = 0; list < (inline_params ? 2 : 1); list++) {
        int32_t kws = r.i32();
        for (int32_t k = 0; k < kws && r.ok; k++) r.str();
    }
    return r.i32();
}

// In 2020 the constant buffers and bindings follow the code and vertex channel map.
// 2021.2+ stores them in a separate versioned entry.
void read_params(const uint8_t* p, size_t n, ProgramVariant& v, bool inline_params = false) {
    Reader r{p, n};
    if (inline_params) {
        int32_t size = read_code_size(r, true);
        if (!r.ok || size <= 0 || size_t(size) > n - r.pos) return;
        r.pos += size_t(size);
        r.align();
        r.i32();  // source channel mask
        int32_t channels = r.i32();
        if (!r.ok || channels < 0 || size_t(channels) > (n - r.pos) / 8) return;
        r.pos += size_t(channels) * 8;
    } else {
        r.i32();  // blob version
    }
    int32_t cb_count = r.i32();
    for (int32_t c = 0; c < cb_count && r.ok; c++) {
        CBLayout cb;
        cb.name = r.str();
        cb.size = r.i32();
        int32_t params = r.i32();
        for (int32_t k = 0; k < params && r.ok; k++) {
            CBParam cp;
            cp.name = r.str();
            cp.type = r.i32();
            cp.rows = r.i32();
            cp.columns = r.i32();
            cp.matrix = r.i32() > 0;
            cp.array_size = r.i32();
            cp.offset = r.i32();
            cp.prop = property_id(cp.name);
            normalize_vector_param(cp);
            cb.params.push_back(cp);
        }
        int32_t structs = r.i32();
        for (int32_t k = 0; k < structs && r.ok; k++) {
            std::string sname = r.str();
            r.i32();  // index
            r.i32();  // array size
            r.i32();  // struct size
            int32_t members = r.i32();
            for (int32_t m = 0; m < members && r.ok; m++) {
                CBParam cp;
                cp.name = sname + "." + r.str();
                cp.type = r.i32();
                cp.rows = r.i32();
                cp.columns = r.i32();
                cp.matrix = r.i32() > 0;
                cp.array_size = r.i32();
                cp.offset = r.i32();
                cp.prop = property_id(cp.name);
                normalize_vector_param(cp);
                cb.params.push_back(cp);
            }
        }
        cb.prop = property_id(cb.name);
        v.cbs.push_back(std::move(cb));
    }
    int32_t binds = r.i32();
    for (int32_t b = 0; b < binds && r.ok; b++) {
        std::string name = r.str();
        int32_t type = r.i32();
        if (type == 0) {
            TexBinding t;
            t.name = name;
            t.prop = property_id(name);
            t.slot = r.i32();
            t.sampler_slot = r.i32();
            uint32_t extra = uint32_t(r.i32());
            t.dim = int(extra >> 1);
            v.textures.push_back(t);
        } else if (type == 1) {
            int32_t slot = r.i32();
            r.i32();  // array size
            for (CBLayout& cb : v.cbs)
                if (cb.name == name) cb.slot = slot;
        } else if (type == 4) {
            InlineSampler s;
            s.slot = r.i32();
            s.flags = uint32_t(r.i32());
            v.samplers.push_back(s);
        } else {
            r.i32();
            r.i32();
        }
    }
    if (!r.ok) RWARN("shader", "parameter entry ends early");
}

// Parse stage-level m_CommonParameters once per stage rather than re-walking the Value tree per variant.
std::shared_ptr<StageCommonParams> parse_common(V common, const std::map<int, std::string>& names) {
    auto out = std::make_shared<StageCommonParams>();
    auto name_of = [&](V idx) {
        auto it = names.find(int(idx.i(-1)));
        return it == names.end() ? std::string() : it->second;
    };
    V cbs = common["m_ConstantBuffers"];
    for (size_t i = 0; i < cbs.size(); i++) {
        V c = cbs.at(i);
        std::string name = name_of(c["m_NameIndex"]);
        CBLayout* target = nullptr;
        for (CBLayout& cb : out->cbs)
            if (cb.name == name) target = &cb;
        if (!target) {
            out->cbs.emplace_back();
            target = &out->cbs.back();
            target->name = name;
            target->prop = property_id(name);
        }
        target->size = std::max(target->size, int(c["m_Size"].i()));
        V mats = c["m_MatrixParams"];
        for (size_t k = 0; k < mats.size(); k++) {
            CBParam p;
            p.name = name_of(mats.at(k)["m_NameIndex"]);
            p.prop = property_id(p.name);
            p.offset = int(mats.at(k)["m_Index"].i());
            p.array_size = int(mats.at(k)["m_ArraySize"].i());
            p.type = int(mats.at(k)["m_Type"].i());
            p.rows = p.columns = int(mats.at(k)["m_RowCount"].i(4));
            p.matrix = true;
            target->params.push_back(p);
        }
        V vecs = c["m_VectorParams"];
        for (size_t k = 0; k < vecs.size(); k++) {
            CBParam p;
            p.name = name_of(vecs.at(k)["m_NameIndex"]);
            p.prop = property_id(p.name);
            p.offset = int(vecs.at(k)["m_Index"].i());
            p.array_size = int(vecs.at(k)["m_ArraySize"].i());
            p.type = int(vecs.at(k)["m_Type"].i());
            p.rows = int(vecs.at(k)["m_Dim"].i(4));
            target->params.push_back(p);
        }
    }
    V binds = common["m_ConstantBufferBindings"];
    for (size_t i = 0; i < binds.size(); i++) {
        out->cb_bindings.push_back({name_of(binds.at(i)["m_NameIndex"]), int(binds.at(i)["m_Index"].i())});
    }
    V texs = common["m_TextureParams"];
    for (size_t i = 0; i < texs.size(); i++) {
        TexBinding t;
        t.name = name_of(texs.at(i)["m_NameIndex"]);
        t.prop = property_id(t.name);
        t.slot = int(texs.at(i)["m_Index"].i());
        t.sampler_slot = int(texs.at(i)["m_SamplerIndex"].i(-1));
        t.dim = int(texs.at(i)["m_Dim"].i(2));
        out->textures.push_back(t);
    }
    V samplers = common["m_Samplers"];
    for (size_t i = 0; i < samplers.size(); i++) {
        InlineSampler s;
        s.flags = uint32_t(samplers.at(i)["sampler"].i());
        s.slot = int(samplers.at(i)["bindPoint"].i());
        out->samplers.push_back(s);
    }
    return out;
}

void merge_common_params(const StageCommonParams& common, ProgramVariant& v) {
    for (const CBLayout& c : common.cbs) {
        CBLayout* target = nullptr;
        for (CBLayout& cb : v.cbs)
            if (cb.name == c.name) target = &cb;
        if (!target) {
            v.cbs.emplace_back();
            target = &v.cbs.back();
            target->name = c.name;
            target->prop = c.prop;
        }
        target->size = std::max(target->size, c.size);
        target->params.insert(target->params.end(), c.params.begin(), c.params.end());
    }
    for (const auto& b : common.cb_bindings) {
        for (CBLayout& cb : v.cbs)
            if (cb.name == b.first) cb.slot = b.second;
    }
    v.textures.insert(v.textures.end(), common.textures.begin(), common.textures.end());
    v.samplers.insert(v.samplers.end(), common.samplers.begin(), common.samplers.end());
}

// A matrix's packing from the program's own reflection data: Unity's parameter data gives its rows and columns but
// not whether HLSL packed it row_major or column_major, and the two put different bytes in each register.
void apply_matrix_packing(const uint8_t* dxbc, size_t size, ProgramVariant& v) {
    bool any = false;
    for (const CBLayout& cb : v.cbs)
        for (const CBParam& cp : cb.params) any |= cp.matrix;
    std::vector<DxbcConstant> ks;
    if (!any || !dxbc_constants(dxbc, size, ks)) return;
    for (CBLayout& cb : v.cbs)
        for (CBParam& cp : cb.params) {
            if (!cp.matrix) continue;
            for (const DxbcConstant& k : ks)
                if ((k.cls == 2 || k.cls == 3) && int(k.offset) == cp.offset && k.name == cp.name && k.buffer == cb.name) {
                    cp.row_major = k.cls == 2;
                    cp.rows = k.rows;
                    cp.columns = k.columns;
                }
        }
}

// The names behind a variant's slots, for backends that bind by name (gfx::ProgramLayout).
gfx::ProgramLayout layout_of(const ProgramVariant& v) {
    gfx::ProgramLayout l;
    for (const CBLayout& cb : v.cbs) {
        if (cb.slot < 0) continue;
        for (const CBParam& cp : cb.params) {
            l.constants.push_back({cp.name, cb.slot, cp.offset, std::min(param_bytes(cp), std::max(0, cb.size - cp.offset))});
        }
    }
    for (const TexBinding& t : v.textures) l.textures.push_back({t.name, t.slot, t.sampler_slot});
    return l;
}

bool pass_uses_straight_alpha(const PassState& st) {
    // UnityEngine.Rendering.BlendMode.SrcAlpha == 5 (constant pass state, not a material property).
    return st.src.prop < 0 && st.src.value == 5.0f;
}

bool pass_is_prepass_final(const std::map<std::string, std::string>& tags) {
    for (const auto& [k, v] : tags) {
        if (strcasecmp(k.c_str(), "LIGHTMODE") == 0 && strcasecmp(v.c_str(), "PrePassFinal") == 0) return true;
    }
    return false;
}

// Single-pass Cg replacements for Legacy Deferred PrePassFinal can evaluate the main directional light directly
// via _WorldSpaceLightPos0 and _LightColor0 even though Unity's original PrePassFinal DXBC reads _LightBuffer
// and stripped those uniforms from its reflection table. Synthesize a free constant buffer slot for any missing
// one that the matched Cg stage source references so GXM binds it and cg_defines emits HAS_* consistently on
// both Vita and PC --export-cg-jobs.
void inject_cg_prepass_final_light_params(ProgramVariant& pv, const CgProgram& cg, gfx::Stage stage) {
    const std::string& src = (stage == gfx::Stage::Vertex) ? cg.vertex : cg.fragment;
    const bool src_pos = src.find("_WorldSpaceLightPos0") != std::string::npos;
    const bool src_col = src.find("_LightColor0") != std::string::npos;
    if (!src_pos && !src_col) return;
    bool has_pos = false, has_col = false;
    uint32_t used_slots = 0;
    for (const CBLayout& cb : pv.cbs) {
        if (cb.slot >= 0 && cb.slot < 32) used_slots |= (1u << cb.slot);
        for (const CBParam& cp : cb.params) {
            if (cp.name == "_WorldSpaceLightPos0") has_pos = true;
            else if (cp.name == "_LightColor0") has_col = true;
        }
    }
    const bool add_pos = src_pos && !has_pos;
    const bool add_col = src_col && !has_col;
    if (!add_pos && !add_col) return;
    int free_slot = -1;
    for (int s = 0; s < 14; ++s) {
        if ((used_slots & (1u << s)) == 0) {
            free_slot = s;
            break;
        }
    }
    if (free_slot < 0) return;
    CBLayout syn;
    syn.name = "$RadicalLight";
    syn.prop = property_id(syn.name);
    syn.slot = free_slot;
    int off = 0;
    auto push_vec4 = [&](const char* name) {
        CBParam cp;
        cp.prop = property_id(name);
        cp.name = name;
        cp.offset = off;
        cp.type = 0;
        cp.rows = 4;
        cp.columns = 1;
        syn.params.push_back(std::move(cp));
        off += 16;
    };
    if (add_pos) push_vec4("_WorldSpaceLightPos0");
    if (add_col) push_vec4("_LightColor0");
    syn.size = off;
    pv.cbs.push_back(std::move(syn));
}

// In 2020 the keyword indices refer to this pass's name table, not a shader-wide list.
void read_pass_keywords(V indices, bool local, const std::map<int, std::string>& names, ShaderData& data,
                        std::vector<uint16_t>& keywords) {
    for (size_t i = 0; i < indices.size(); i++) {
        auto name = names.find(int(indices.at(i).i()));
        if (name == names.end()) continue;
        auto& keys = data.keyword_names;
        size_t id = std::find(keys.begin(), keys.end(), name->second) - keys.begin();
        if (id > UINT16_MAX) continue;
        if (id == keys.size()) {
            keys.push_back(name->second);
            data.keyword_flags.push_back(local ? 1 : 0);
        }
        keywords.push_back(uint16_t(id));
    }
}

void read_stage(V prog, gfx::Stage stage, const std::shared_ptr<const ShaderBlob>& blob,
                const std::map<int, std::string>& names, const std::string& shader, int pass, const char* what,
                ShaderData& data, bool pass_straight_alpha, bool is_prepass_final, StageProgram& out) {
    V tiers = prog["m_PlayerSubPrograms"];
    V flat = prog["m_SubPrograms"];
    const bool inline_params = !tiers && flat.size() && flat.at(0)["m_GlobalKeywordIndices"];
    V param_tiers = prog["m_ParameterBlobIndices"];
    std::shared_ptr<StageCommonParams> common = parse_common(prog["m_CommonParameters"], names);
    std::set<std::vector<uint16_t>> seen_keywords;
    for (size_t t = 0; t < (inline_params ? 1 : tiers.size()); t++) {
        V list = inline_params ? flat : tiers.at(t);
        V params = param_tiers.at(t);
        for (size_t i = 0; i < list.size(); i++) {
            V sp = list.at(i);
            int type = int(sp["m_GpuProgramType"].i());
            if (!is_d3d11_type(type, stage)) continue;
            ProgramVariant pv;
            pv.gpu_program_type = type;
            if (inline_params) {
                read_pass_keywords(sp["m_GlobalKeywordIndices"], false, names, data, pv.keywords);
                read_pass_keywords(sp["m_LocalKeywordIndices"], true, names, data, pv.keywords);
            } else {
                V kw = sp["m_KeywordIndices"];
                pv.keywords.reserve(kw.size());
                for (size_t k = 0; k < kw.size(); k++) pv.keywords.push_back(uint16_t(kw.at(k).i()));
            }
            std::sort(pv.keywords.begin(), pv.keywords.end());
            // The same keyword set can appear once per tier; keep the first.
            if (!seen_keywords.insert(pv.keywords).second) continue;
            const int32_t blob_idx = int32_t(sp["m_BlobIndex"].i());
            if (blob_idx < 0 || size_t(blob_idx) >= blob->entries.size()) {
                RWARN("shader", "%s: subprogram blob entry %d missing", what, blob_idx);
                continue;
            }
            auto def = std::make_shared<ProgramVariant::Deferred>();
            def->blob = blob;
            def->common = common;
            def->blob_index = blob_idx;
            def->inline_params = inline_params;
            def->param_blob_index = params.size() > i ? int32_t(params.at(i).i()) : -1;
            def->stage = stage;
            def->shader = shader;
            def->pass = pass;
            def->pass_straight_alpha = pass_straight_alpha;
            def->pass_is_prepass_final = is_prepass_final;
            def->keyword_names.reserve(pv.keywords.size());
            for (uint16_t k : pv.keywords)
                if (k < data.keyword_names.size()) def->keyword_names.push_back(data.keyword_names[k]);
            pv.deferred = std::move(def);
            pv.materialized = false;
            out.variants.push_back(std::move(pv));
        }
    }
}

bool pass_warmed_up(const ShaderPass& p) {
    if (p.type != 0) return false;
    for (const auto& t : p.tags)
        if (strcasecmp(t.first.c_str(), "LightMode") == 0) {
            const std::string& m = t.second;
            return strcasecmp(m.c_str(), "Always") == 0 || strcasecmp(m.c_str(), "ForwardBase") == 0 ||
                   strcasecmp(m.c_str(), "SRPDefaultUnlit") == 0;
        }
    return true;
}

}  // namespace

bool shader_prewarm_postfx_enabled() {
    static const bool on = env_switch("RADICAL_SHADER_PREWARM_POSTFX", true);
    return on;
}

namespace {

struct DiscoveredRefKey {
    const serialize::SerializedFile* file = nullptr;
    int64_t path_id = 0;
    bool operator==(const DiscoveredRefKey& o) const noexcept { return file == o.file && path_id == o.path_id; }
};

struct DiscoveredRefKeyHash {
    size_t operator()(const DiscoveredRefKey& k) const noexcept {
        const uintptr_t f = reinterpret_cast<uintptr_t>(k.file);
        return static_cast<size_t>((uint64_t(f) * 11400714819323198485ull) ^ uint64_t(k.path_id));
    }
};

struct DiscoveredShaderState {
    const serialize::AssetDatabase* db = nullptr;
    bool scanned_global = false;
    bool scene_has_postprocess_layer = false;
    std::vector<serialize::ObjectRef> pending;
    std::unordered_set<DiscoveredRefKey, DiscoveredRefKeyHash> seen_refs;
    std::unordered_set<const ShaderData*> warmed_extra;
};

DiscoveredShaderState& discovered_state() {
    static DiscoveredShaderState s;
    return s;
}

void reset_discovered_if_db_changed() {
    if (!assets::is_open()) return;
    const serialize::AssetDatabase* cur = &assets::db();
    auto& st = discovered_state();
    if (st.db != cur) {
        st.db = cur;
        st.scanned_global = false;
        st.scene_has_postprocess_layer = false;
        st.pending.clear();
        st.seen_refs.clear();
        st.warmed_extra.clear();
    }
}

#ifdef __vita__
bool has_any_matrix_param(const ProgramVariant& pv) {
    for (const CBLayout& cb : pv.cbs)
        for (const CBParam& cp : cb.params)
            if (cp.matrix) return true;
    return false;
}
#endif

// Forward declaration for warmup_scene_shaders().
const ProgramVariant* select_variant_impl(const ShaderData& s, const StageProgram& p,
                                          const std::vector<std::string>& keywords, bool only_if_precompiled);

void scan_canonical_object_transform(ProgramVariant& pv, const uint8_t* dxbc, uint32_t dxbc_size) {
    static const int32_t o2w = property_id("unity_ObjectToWorld");
    static const int32_t gl_mvp_id = property_id("glstate_matrix_mvp");
    static const int32_t flip_id = property_id("_Flip");
    int pos_reg = dxbc_input_register(dxbc, dxbc_size, "POSITION", 0);
    if (pos_reg < 0) return;
    int flip_slot = -1, flip_reg = -1, flip_comp = 0;
    for (const CBLayout& cb : pv.cbs)
        for (const CBParam& cp : cb.params)
            if (cp.prop == flip_id && !cp.matrix && (cp.type == 0 || cp.type == 3) && cp.rows >= 2 &&
                cb.slot >= 0 && (cp.offset % 4) == 0 && ((cp.offset % 16) / 4) <= 2) {
                flip_slot = cb.slot;
                flip_reg = cp.offset / 16;
                flip_comp = (cp.offset % 16) / 4;
            }
    for (const CBLayout& cb : pv.cbs)
        for (const CBParam& cp : cb.params) {
            if (!cp.matrix || cp.columns != 4 || cp.offset % 16 != 0 || cb.slot < 0) continue;
            if (cp.prop == o2w && !cp.row_major) {
                uint8_t order[3] = {1, 0, 2};
                if (canonical_object_transform(dxbc, dxbc_size, pos_reg, cb.slot, cp.offset / 16, order)) {
                    pv.canonical_object_transform = true;
                    std::memcpy(pv.canonical_transform_order, order, 3);
                } else if (flip_slot >= 0 &&
                           canonical_object_transform_with_flip(dxbc, dxbc_size, pos_reg, cb.slot, cp.offset / 16,
                                                                flip_slot, flip_reg, flip_comp, order)) {
                    pv.canonical_object_transform_with_flip = true;
                    std::memcpy(pv.canonical_transform_order, order, 3);
                }
            } else if (cp.prop == gl_mvp_id && !cp.row_major) {
                // Only column-major glstate_matrix_mvp matches both DXBC and Vita's builtin Cg path
                // (builtin_cg.cpp HAS_glstate_matrix_mvp consumes 4 columns and has no unity_MatrixMVP branch).
                uint8_t order[3] = {1, 0, 2};
                const bool have_o2w = pv.canonical_object_transform || pv.canonical_object_transform_with_flip;
                if (canonical_object_transform(dxbc, dxbc_size, pos_reg, cb.slot, cp.offset / 16, order)) {
                    pv.canonical_mvp_transform = true;
                    if (!have_o2w) std::memcpy(pv.canonical_transform_order, order, 3);
                } else if (flip_slot >= 0 &&
                           canonical_object_transform_with_flip(dxbc, dxbc_size, pos_reg, cb.slot, cp.offset / 16,
                                                                flip_slot, flip_reg, flip_comp, order)) {
                    pv.canonical_mvp_transform_with_flip = true;
                    if (!have_o2w) std::memcpy(pv.canonical_transform_order, order, 3);
                }
            }
        }
}

void ensure_variant_ready_impl(const ProgramVariant& cv, bool force_dxbc, bool only_if_precompiled) {
    if (cv.materialized) return;
    auto& pv = const_cast<ProgramVariant&>(cv);
    std::shared_ptr<const ProgramVariant::Deferred> def = pv.deferred;
    if (!def || !def->blob) {
        pv.materialized = true;
        return;
    }
    const bool keep_cache = g_warmup_keep_blob_cache;
    if (keep_cache && g_warmup_blobs) g_warmup_blobs->push_back(def->blob);
#ifdef __vita__
    if (shader_prewarm_postfx_enabled()) {
        std::vector<uint8_t> param_scratch;
        std::shared_ptr<const std::vector<uint8_t>> param_pin;
        const uint8_t* pp = nullptr;
        size_t pn = 0;
        int param_seg = -1;
        const std::vector<uint8_t>* param_buf = nullptr;
        const int param_index = def->inline_params ? def->blob_index : def->param_blob_index;
        if (param_index >= 0) {
            if (def->blob->entry(size_t(param_index), keep_cache, param_scratch, param_pin, pp, pn, param_seg,
                                 param_buf, /*partial=*/true)) {
                if (keep_cache && g_warmup_peak_cache)
                    *g_warmup_peak_cache = std::max(*g_warmup_peak_cache, def->blob->cached_data.capacity());
                read_params(pp, pn, pv, def->inline_params);
            } else {
                RWARN("shader", "%s pass %d: parameter blob entry %d out of range or failed to decompress",
                      def->shader.c_str(), def->pass, param_index);
            }
        }
        if (def->common) merge_common_params(*def->common, pv);
        ProgramKey key{def->shader, def->pass, def->stage, def->keyword_names, def->pass_straight_alpha};
        const CgProgram* cg = find_cg_program(key);
        if (def->pass_is_prepass_final && cg) inject_cg_prepass_final_light_params(pv, *cg, def->stage);
        gfx::ProgramLayout layout = layout_of(pv);
        if (only_if_precompiled) {
            const bool precompiled =
                cg && gfx::gxm::has_precompiled_entry(
                          key.stage, key.stage == gfx::Stage::Vertex ? cg->vertex : cg->fragment,
                          cg_defines(*cg, key, layout));
            // warm_variant also makes a variant no Cg program covers (it draws nothing, and nothing is compiled for
            // it): its first draw then doesn't read the shader's program blob either.
            if (!precompiled && !(g_warm_no_cg_too && !cg)) {
                pv.cbs.clear();
                pv.textures.clear();
                pv.samplers.clear();
                return;
            }
        }
        const bool need_dxbc_hash = force_dxbc || texture_pack::active();
        const bool need_dxbc = need_dxbc_hash || has_any_matrix_param(pv);
        bool ok = true;
        const uint8_t* dxbc = nullptr;
        uint32_t dxbc_size = 0;
        std::vector<uint8_t> prog_scratch;
        std::shared_ptr<const std::vector<uint8_t>> prog_pin;
        if (need_dxbc) {
            ok = false;
            const uint8_t* p = nullptr;
            size_t n = 0;
            int prog_seg = -1;
            const std::vector<uint8_t>* prog_buf = nullptr;
            const int blob_seg = def->blob->entry_segment(size_t(def->blob_index));
            bool got_prog = false;
            if (blob_seg >= 0 && blob_seg == param_seg && param_buf &&
                def->blob->slice_from_segment(size_t(def->blob_index), *param_buf, p, n)) {
                prog_seg = blob_seg;
                prog_buf = param_buf;
                got_prog = true;
            } else {
                got_prog = def->blob->entry(size_t(def->blob_index), keep_cache, prog_scratch, prog_pin, p, n,
                                            prog_seg, prog_buf, /*partial=*/true);
                if (got_prog && keep_cache && g_warmup_peak_cache)
                    *g_warmup_peak_cache = std::max(*g_warmup_peak_cache, def->blob->cached_data.capacity());
            }
            if (!got_prog) {
                RWARN("shader", "%s pass %d: subprogram blob entry %d out of range or failed to decompress",
                      def->shader.c_str(), def->pass, def->blob_index);
            } else {
                Reader r{p, n};
                int32_t code_size = read_code_size(r, def->inline_params);
                if (!r.ok || code_size <= 0 || r.pos + size_t(code_size) > n) {
                    RWARN("shader", "%s pass %d: bad subprogram entry %d", def->shader.c_str(), def->pass,
                          def->blob_index);
                } else {
                    const uint8_t* code = p + r.pos;
                    for (int32_t k = 0; k + 4 <= code_size && k < 128; k++)
                        if (std::memcmp(code + k, "DXBC", 4) == 0) {
                            dxbc = code + k;
                            break;
                        }
                    if (!dxbc || dxbc + 28 > code + code_size) {
                        RWARN("shader", "%s pass %d: no DXBC in subprogram entry %d", def->shader.c_str(), def->pass,
                              def->blob_index);
                    } else {
                        std::memcpy(&dxbc_size, dxbc + 24, 4);
                        if (dxbc + dxbc_size > code + code_size) dxbc_size = uint32_t(code + code_size - dxbc);
                        apply_matrix_packing(dxbc, dxbc_size, pv);
                        if (need_dxbc_hash) sha256(dxbc, dxbc_size, pv.sha256);
                        layout = layout_of(pv);
                        ok = true;
                    }
                }
            }
        }
        if (ok) {
            pv.cg = cg;
            pv.has_cg = pv.cg != nullptr;
            if (pv.cg) cg_program_digest(*pv.cg, key, layout, pv.cg_sha256);
            if (gfx::Device* dev = render::device()) pv.program = make_program(dev, key, dxbc, dxbc_size, layout);
            pv.key = std::move(key);
            pv.layout = layout;
            if (dxbc && def->stage == gfx::Stage::Vertex && pv.program)
                scan_canonical_object_transform(pv, dxbc, dxbc_size);
            if (g_warmup_materialized) (*g_warmup_materialized)++;
        }
        pv.deferred.reset();
        pv.materialized = true;
        return;
    }
#else
    (void)force_dxbc;
    (void)only_if_precompiled;
#endif
    std::vector<uint8_t> prog_scratch;
    std::shared_ptr<const std::vector<uint8_t>> prog_pin;
    const uint8_t* p = nullptr;
    size_t n = 0;
    int prog_seg = -1;
    const std::vector<uint8_t>* prog_buf = nullptr;
    bool ok = false;
    // When a separate parameter blob shares the same segment as the program entry, request a prefix
    // large enough to cover both so prefix fallback never truncates before param_blob_index.
    size_t min_prefix = 0;
    if (!def->inline_params && def->param_blob_index >= 0) {
        const int blob_seg = def->blob->entry_segment(size_t(def->blob_index));
        if (blob_seg >= 0 && blob_seg == def->blob->entry_segment(size_t(def->param_blob_index))) {
            min_prefix = def->blob->entry_end(size_t(def->param_blob_index));
        }
    }
    if (!def->blob->entry(size_t(def->blob_index), keep_cache, prog_scratch, prog_pin, p, n, prog_seg, prog_buf,
                          /*partial=*/!keep_cache, min_prefix)) {
        RWARN("shader", "%s pass %d: subprogram blob entry %d out of range or failed to decompress",
              def->shader.c_str(), def->pass, def->blob_index);
    } else {
        if (keep_cache && g_warmup_peak_cache)
            *g_warmup_peak_cache = std::max(*g_warmup_peak_cache, def->blob->cached_data.capacity());
        Reader r{p, n};
        int32_t code_size = read_code_size(r, def->inline_params);
        if (!r.ok || code_size <= 0 || r.pos + size_t(code_size) > n) {
            RWARN("shader", "%s pass %d: bad subprogram entry %d", def->shader.c_str(), def->pass, def->blob_index);
        } else {
            const uint8_t* code = p + r.pos;
            const uint8_t* dxbc = nullptr;
            for (int32_t k = 0; k + 4 <= code_size && k < 128; k++)
                if (std::memcmp(code + k, "DXBC", 4) == 0) {
                    dxbc = code + k;
                    break;
                }
            if (!dxbc || dxbc + 28 > code + code_size) {
                RWARN("shader", "%s pass %d: no DXBC in subprogram entry %d", def->shader.c_str(), def->pass,
                      def->blob_index);
            } else {
                uint32_t dxbc_size = 0;
                std::memcpy(&dxbc_size, dxbc + 24, 4);
                if (dxbc + dxbc_size > code + code_size) dxbc_size = uint32_t(code + code_size - dxbc);
                if (def->inline_params) {
                    read_params(p, n, pv, true);
                } else if (def->param_blob_index >= 0) {
                    const uint8_t* pp = nullptr;
                    size_t pn = 0;
                    const int param_seg = def->blob->entry_segment(size_t(def->param_blob_index));
                    if (param_seg >= 0 && param_seg == prog_seg && prog_buf &&
                        def->blob->slice_from_segment(size_t(def->param_blob_index), *prog_buf, pp, pn)) {
                        // Reuse the already-decompressed segment buffer without invalidating dxbc.
                        read_params(pp, pn, pv);
                    } else {
                        // Different segment (or prefix buffer stopped before param_blob_index): decompress
                        // into a local scratch/pin so dxbc (pointing into prog_buf) stays valid.
                        std::vector<uint8_t> param_scratch;
                        std::shared_ptr<const std::vector<uint8_t>> param_pin;
                        int dummy_seg = -1;
                        const std::vector<uint8_t>* dummy_buf = nullptr;
                        if (def->blob->entry(size_t(def->param_blob_index), false, param_scratch, param_pin, pp, pn,
                                             dummy_seg, dummy_buf, /*partial=*/true))
                            read_params(pp, pn, pv);
                        else
                            RWARN("shader", "%s pass %d: parameter blob entry %d out of range or failed to decompress",
                                  def->shader.c_str(), def->pass, def->param_blob_index);
                    }
                }
                if (def->common) merge_common_params(*def->common, pv);
                apply_matrix_packing(dxbc, dxbc_size, pv);
                sha256(dxbc, dxbc_size, pv.sha256);
                ProgramKey key{def->shader, def->pass, def->stage, def->keyword_names, def->pass_straight_alpha};
                pv.cg = find_cg_program(key);
                if (def->pass_is_prepass_final && pv.cg) inject_cg_prepass_final_light_params(pv, *pv.cg, def->stage);
                const gfx::ProgramLayout layout = layout_of(pv);
                pv.has_cg = pv.cg != nullptr;
                if (pv.cg) cg_program_digest(*pv.cg, key, layout, pv.cg_sha256);
                if (gfx::Device* dev = render::device()) pv.program = make_program(dev, key, dxbc, dxbc_size, layout);
                pv.key = std::move(key);
                pv.layout = layout;
                if (def->stage == gfx::Stage::Vertex && pv.program)
                    scan_canonical_object_transform(pv, dxbc, dxbc_size);
                ok = true;
            }
        }
    }
    if (ok && g_warmup_materialized) (*g_warmup_materialized)++;
    pv.deferred.reset();
    pv.materialized = true;
}

struct GraphicsSettingsShadersRaw {
    std::vector<serialize::unity::PPtr> always_included;
};
const serialize::Field kPPtrElemFields[] = {
    RADICAL_SER_FIELD(serialize::unity::PPtr, "m_FileID", I32, file_id),
    RADICAL_SER_FIELD(serialize::unity::PPtr, "m_PathID", I64, path_id),
};
const serialize::FieldTable kPPtrElemTable = {"PPtr", kPPtrElemFields, 2};
const serialize::ArrayOps kPPtrVecOps = {&kPPtrElemTable,
                                         serialize::vec_resize<std::vector<serialize::unity::PPtr>>,
                                         serialize::vec_at<std::vector<serialize::unity::PPtr>>};
const serialize::Field kGraphicsSettingsShadersFields[] = {
    RADICAL_SER_ARRAY_OPT(GraphicsSettingsShadersRaw, "m_AlwaysIncludedShaders", always_included, &kPPtrVecOps),
};
const serialize::FieldTable kGraphicsSettingsShadersTable = {"GraphicsSettings", kGraphicsSettingsShadersFields, 1};

void scan_global_discovered_shaders() {
    reset_discovered_if_db_changed();
    auto& st = discovered_state();
    if (st.scanned_global || !assets::is_open()) return;
    st.scanned_global = true;
    serialize::AssetDatabase& db = assets::db();
    serialize::SerializedFile* ggm = db.file("globalgamemanagers");
    if (!ggm) return;
    if (const serialize::unity::ResourceManager* rm = db.resource_manager()) {
        for (const serialize::unity::ResourceManager::Entry& e : rm->container) {
            serialize::ObjectHandle h = db.resolve(ggm, e.object);
            if (h && h.class_id() == int32_t(ClassID::Shader))
                register_discovered_shader(serialize::ObjectRef::from(h));
        }
    }
    for (const serialize::ObjectInfo& o : ggm->objects()) {
        if (ggm->object_class_id(o) != 30) continue;  // GraphicsSettings
        GraphicsSettingsShadersRaw gs;
        if (db.load_into(serialize::ObjectHandle{ggm, &o}, kGraphicsSettingsShadersTable, &gs)) {
            for (const serialize::unity::PPtr& p : gs.always_included) {
                serialize::ObjectHandle h = db.resolve(ggm, p);
                if (h && h.class_id() == int32_t(ClassID::Shader))
                    register_discovered_shader(serialize::ObjectRef::from(h));
            }
        }
        break;
    }
}

void warm_extra_shader(const ShaderData& sd) {
    const SubShader* sub = sd.active();
    if (!sub) return;
#ifdef __vita__
    std::vector<const CgProgram*> progs;
    collect_cg_programs_for_shader(sd.name, progs);
    if (progs.empty()) return;
    auto warm_pair = [&](const ShaderPass& pass, const std::vector<std::string>& kws) {
        const ProgramVariant* vs = select_variant_impl(sd, pass.vs, kws, /*only_if_precompiled=*/true);
        const ProgramVariant* ps = select_variant_impl(sd, pass.ps, kws, /*only_if_precompiled=*/true);
        if (!vs || !ps || !vs->program || !ps->program) return;
        const CgProgram* pair_cg =
            pick_cg_pair_program(vs->cg, ps->cg, vs->key.shader, vs->key.pass, vs->key.keywords, ps->key.keywords);
        if (!pair_cg) return;
        const std::vector<std::string> vs_extra =
            pair_cg->cross_stage_light_defines
                ? forward_add_vs_extra_defines(vs->key, vs->layout, ps->key, ps->layout)
                : std::vector<std::string>{};
        if ((pair_cg != vs->cg || !vs_extra.empty()) &&
            !gfx::gxm::has_precompiled_entry(gfx::Stage::Vertex, pair_cg->vertex,
                                             cg_defines(*pair_cg, vs->key, vs->layout, vs_extra)))
            return;
        if (pair_cg != ps->cg &&
            !gfx::gxm::has_precompiled_entry(gfx::Stage::Fragment, pair_cg->fragment,
                                             cg_defines(*pair_cg, ps->key, ps->layout)))
            return;
        pair_programs(*vs, *ps);
        if (pair_cg->sprite_spot_scissor && !pair_cg->game && pair_cg->pass == 0) {
            const std::vector<std::string> gextra{"RADICAL_SPRITE_GRID"};
            if (gfx::gxm::has_precompiled_entry(gfx::Stage::Vertex, pair_cg->vertex,
                                                cg_defines(*pair_cg, vs->key, vs->layout, gextra)))
                sprite_grid_vertex_program(*vs, *ps);
        }
    };
    for (const CgProgram* cg : progs) {
        if (!cg || cg->pass < 0 || size_t(cg->pass) >= sub->passes.size()) continue;
        const ShaderPass& pass = sub->passes[size_t(cg->pass)];
        if (pass.type != 0) continue;
        if (cg->allowed_keywords.empty()) {
            warm_pair(pass, cg->keywords);
        } else if (cg->allowed_keywords.size() <= 3) {
            const size_t n = cg->allowed_keywords.size();
            const size_t combos = size_t(1) << n;
            for (size_t mask = 0; mask < combos; mask++) {
                std::vector<std::string> kws = cg->keywords;
                for (size_t bit = 0; bit < n; bit++)
                    if (mask & (size_t(1) << bit)) {
                        const std::string& kw = cg->allowed_keywords[bit];
                        if (std::find(kws.begin(), kws.end(), kw) == kws.end()) kws.push_back(kw);
                    }
                warm_pair(pass, kws);
            }
        } else {
            warm_pair(pass, cg->keywords);
            for (const std::string& kw : cg->allowed_keywords) {
                std::vector<std::string> kws = cg->keywords;
                if (std::find(kws.begin(), kws.end(), kw) == kws.end()) kws.push_back(kw);
                warm_pair(pass, kws);
            }
        }
    }
#else
    static const std::vector<std::string> kEmpty;
    for (const ShaderPass& pass : sub->passes) {
        if (!pass_warmed_up(pass)) continue;
        const ProgramVariant* vs = select_variant_impl(sd, pass.vs, kEmpty, false);
        const ProgramVariant* ps = select_variant_impl(sd, pass.ps, kEmpty, false);
        if (vs && ps) pair_programs(*vs, *ps);
    }
#endif
}

}  // namespace

void register_discovered_shader(serialize::ObjectRef ref) {
    if (!ref) return;
    reset_discovered_if_db_changed();
    auto& st = discovered_state();
    if (st.seen_refs.insert(DiscoveredRefKey{ref.file, ref.path_id}).second) st.pending.push_back(ref);
}

void purge_shader_warmup_files(const std::unordered_set<const serialize::SerializedFile*>& closed) {
    if (closed.empty()) return;
    auto& st = discovered_state();
    if (!st.pending.empty()) {
        st.pending.erase(std::remove_if(st.pending.begin(), st.pending.end(),
                                        [&](const serialize::ObjectRef& r) { return closed.count(r.file) != 0; }),
                         st.pending.end());
    }
    for (auto it = st.seen_refs.begin(); it != st.seen_refs.end();) {
        if (closed.count(it->file) != 0) it = st.seen_refs.erase(it);
        else ++it;
    }
    purge_shader_file_index(closed);
}

size_t pending_discovered_shader_count_for_test() { return discovered_state().pending.size(); }

void note_scene_has_postprocess_layer() {
    reset_discovered_if_db_changed();
    discovered_state().scene_has_postprocess_layer = true;
}

// Main-thread only (device program creation and ProgramVariant::materialized are main-thread only).
void ensure_variant_ready(const ProgramVariant& cv, bool force_dxbc) {
    ensure_variant_ready_impl(cv, force_dxbc, /*only_if_precompiled=*/false);
}

void warmup_scene_shaders() {
    if (!render::device()) return;
    const double t0 = platform::now();
    // Group live materials by shader so each shader's single-segment decompressed cache is released
    // immediately before moving on to the next shader (keeps Vita warm-up peak memory minimal).
    std::vector<Material*> grouped;
    const auto& mats = objects_of_class_raw(ClassID::Material);
    grouped.reserve(mats.size());
    for (Object* o : mats) {
        auto* m = static_cast<Material*>(o);
        if (!m || m->is_destroyed() || !m->shader || m->shader->is_destroyed() || !m->shader->data) continue;
        if (!m->shader->data->active()) continue;
        grouped.push_back(m);
    }
    std::stable_sort(grouped.begin(), grouped.end(), [](const Material* a, const Material* b) {
        return a->shader->data.get() < b->shader->data.get();
    });

    std::vector<std::shared_ptr<const ShaderBlob>> touched;
    size_t materialized = 0;
    size_t peak_cache = 0;
    g_warmup_keep_blob_cache = true;
    g_warmup_blobs = &touched;
    g_warmup_materialized = &materialized;
    g_warmup_peak_cache = &peak_cache;
    auto release_touched = [&]() {
        for (const auto& b : touched)
            if (b) b->release_cache();
        touched.clear();
    };
    const ShaderData* prev_sd = nullptr;
    for (Material* m : grouped) {
        const ShaderData* sd = m->shader->data.get();
        if (sd != prev_sd) {
            release_touched();
            prev_sd = sd;
        }
        const SubShader* sub = sd->active();
        if (!sub) continue;
        for (const ShaderPass& pass : sub->passes) {
            if (!pass_warmed_up(pass)) continue;
            const ProgramVariant* vs = select_variant(*sd, pass.vs, m->keywords);
            const ProgramVariant* ps = select_variant(*sd, pass.ps, m->keywords);
            if (vs && ps) pair_programs(*vs, *ps);
        }
    }
    release_touched();

    size_t extra_shaders = 0;
    if (shader_prewarm_postfx_enabled() && assets::is_open()) {
        scan_global_discovered_shaders();
        auto& st = discovered_state();
        std::vector<serialize::ObjectRef> batch;
        batch.swap(st.pending);
        serialize::AssetDatabase& db = assets::db();
        for (const serialize::ObjectRef& ref : batch) {
            if (!ref.file) continue;
            serialize::ObjectHandle h = db.find(ref.file, ref.path_id);
            if (!h || h.class_id() != int32_t(ClassID::Shader)) continue;
#ifdef __vita__
            if (!assets::is_loaded(h)) {
                serialize::unity::Shader peek;
                if (!db.load(h, peek) || peek.name.empty() || !has_cg_program_for_shader(peek.name)) continue;
            }
#endif
            auto* sh = fast_object_cast<Shader>(assets::load(h));
            if (!sh || sh->is_destroyed() || !sh->data || !sh->data->active()) continue;
            if (!st.warmed_extra.insert(sh->data.get()).second) continue;
            warm_extra_shader(*sh->data);
            release_touched();
            extra_shaders++;
        }
        // Also warm any already-loaded Shader objects (e.g. referenced directly by a loaded ScriptableObject)
        // that have not yet been warmed.
        for (Object* o : objects_of_class_raw(ClassID::Shader)) {
            auto* sh = static_cast<Shader*>(o);
            if (!sh || sh->is_destroyed() || !sh->data || !sh->data->active()) continue;
            if (!st.warmed_extra.insert(sh->data.get()).second) continue;
            warm_extra_shader(*sh->data);
            release_touched();
            extra_shaders++;
        }
    }

    g_warmup_keep_blob_cache = false;
    g_warmup_blobs = nullptr;
    g_warmup_materialized = nullptr;
    g_warmup_peak_cache = nullptr;
    release_touched();
    release_frame_shader_cache();

    if (shader_prewarm_postfx_enabled() && discovered_state().scene_has_postprocess_layer) {
        prewarm_postfx_temporary_rt();
    }

    if (materialized > 0 || extra_shaders > 0)
        RLOG("shader", "warmup: %zu material(s), %zu extra shader(s), materialized %zu variant(s) in %.1f ms (peak cache %.2f MiB)",
             grouped.size(), extra_shaders, materialized, (platform::now() - t0) * 1000.0,
             double(peak_cache) / (1024.0 * 1024.0));
}

void ShaderData::build_property_index() {
    property_index.clear();
    property_index.reserve(properties.size());
    for (uint32_t i = 0; i < uint32_t(properties.size()); i++) {
        property_index.emplace_back(properties[i].prop, i);
    }
    std::stable_sort(property_index.begin(), property_index.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
}

const ShaderProperty* ShaderData::property(int32_t prop) const {
    if (!property_index.empty() && property_index.size() == properties.size()) {
        size_t lo = 0, hi = property_index.size();
        while (lo < hi) {
            const size_t mid = lo + ((hi - lo) >> 1);
            if (property_index[mid].first < prop) lo = mid + 1;
            else hi = mid;
        }
        if (lo < property_index.size() && property_index[lo].first == prop) {
            return &properties[property_index[lo].second];
        }
        return nullptr;
    }
    for (const ShaderProperty& p : properties)
        if (p.prop == prop) return &p;
    return nullptr;
}

const SubShader* ShaderData::active() const {
    const uint32_t n = uint32_t(subshaders.size());
    if (active_sub_idx_ >= 0 && uint32_t(active_sub_idx_) < n && active_sub_count_ == n) {
        const SubShader& s = subshaders[size_t(active_sub_idx_)];
        if (active_pass_idx_ >= 0 && uint32_t(active_pass_idx_) < s.passes.size()) {
            const ShaderPass& p = s.passes[size_t(active_pass_idx_)];
            if (!p.vs.empty() && !p.ps.empty()) return &s;
        }
    }
    for (uint32_t si = 0; si < n; ++si) {
        const SubShader& s = subshaders[si];
        for (uint32_t pi = 0; pi < uint32_t(s.passes.size()); ++pi) {
            const ShaderPass& p = s.passes[pi];
            if (!p.vs.empty() && !p.ps.empty()) {
                active_sub_idx_ = int32_t(si);
                active_pass_idx_ = int32_t(pi);
                active_sub_count_ = n;
                return &s;
            }
        }
    }
    return nullptr;
}

namespace {

namespace ser = serialize;

// Direct FieldTable deserialization for Unity 2019.3+/2021+/Unity 6 Shader assets (class 48).
// Avoids building a serialize::Value DOM tree and reads only the D3D11 platform's compressedBlob slices.

struct FloatValRaw {
    float val = 0.0f;
    std::string name;
};
const ser::Field kFloatValFields[] = {
    RADICAL_SER_FIELD_OPT(FloatValRaw, "val", F32, val),
    RADICAL_SER_FIELD_OPT(FloatValRaw, "name", String, name),
};
const ser::FieldTable kFloatValTable = {"SerializedShaderFloatValue", kFloatValFields, 2};

struct StencilOpRaw {
    FloatValRaw pass, fail, zfail, comp;
};
const ser::Field kStencilOpFields[] = {
    RADICAL_SER_STRUCT_OPT(StencilOpRaw, "pass", pass, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(StencilOpRaw, "fail", fail, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(StencilOpRaw, "zFail", zfail, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(StencilOpRaw, "comp", comp, &kFloatValTable),
};
const ser::FieldTable kStencilOpTable = {"SerializedStencilOp", kStencilOpFields, 4};

struct TagPairRaw {
    std::string first, second;
};
const ser::Field kTagPairFields[] = {
    RADICAL_SER_FIELD(TagPairRaw, "first", String, first),
    RADICAL_SER_FIELD(TagPairRaw, "second", String, second),
};
const ser::FieldTable kTagPairTable = {"TagPair", kTagPairFields, 2};
const ser::ArrayOps kTagPairVecOps = {&kTagPairTable, ser::vec_resize<std::vector<TagPairRaw>>,
                                      ser::vec_at<std::vector<TagPairRaw>>};

struct NameIdxRaw {
    std::string first;
    int32_t second = 0;
};
const ser::Field kNameIdxFields[] = {
    RADICAL_SER_FIELD(NameIdxRaw, "first", String, first),
    RADICAL_SER_FIELD(NameIdxRaw, "second", I32, second),
};
const ser::FieldTable kNameIdxTable = {"NameIdxPair", kNameIdxFields, 2};
const ser::ArrayOps kNameIdxVecOps = {&kNameIdxTable, ser::vec_resize<std::vector<NameIdxRaw>>,
                                      ser::vec_at<std::vector<NameIdxRaw>>};

struct PropRaw {
    std::string name;
    int32_t type = 0;
    uint32_t flags = 0;
    float def0 = 0.0f, def1 = 0.0f, def2 = 0.0f, def3 = 0.0f;
    std::string def_tex_name;
    int32_t def_tex_dim = 2;
};
const ser::Field kPropFields[] = {
    RADICAL_SER_FIELD_OPT(PropRaw, "m_Name", String, name),
    RADICAL_SER_FIELD_OPT(PropRaw, "m_Type", I32, type),
    RADICAL_SER_FIELD_OPT(PropRaw, "m_Flags", U32, flags),
    RADICAL_SER_FIELD_OPT(PropRaw, "m_DefValue[0]", F32, def0),
    RADICAL_SER_FIELD_OPT(PropRaw, "m_DefValue[1]", F32, def1),
    RADICAL_SER_FIELD_OPT(PropRaw, "m_DefValue[2]", F32, def2),
    RADICAL_SER_FIELD_OPT(PropRaw, "m_DefValue[3]", F32, def3),
    RADICAL_SER_FIELD_OPT(PropRaw, "m_DefTexture.m_DefaultName", String, def_tex_name),
    RADICAL_SER_FIELD_OPT(PropRaw, "m_DefTexture.m_TexDim", I32, def_tex_dim),
};
const ser::FieldTable kPropTable = {"SerializedProperty", kPropFields, sizeof kPropFields / sizeof kPropFields[0]};
const ser::ArrayOps kPropVecOps = {&kPropTable, ser::vec_resize<std::vector<PropRaw>>,
                                   ser::vec_at<std::vector<PropRaw>>};

const ser::Field kStringElemField[] = {{"", ser::FieldKind::String, 0}};
const ser::FieldTable kStringElemTable = {"StringElem", kStringElemField, 1};
const ser::ArrayOps kStringVecOps = {&kStringElemTable, ser::vec_resize<std::vector<std::string>>,
                                     ser::vec_at<std::vector<std::string>>};

const ser::Field kU16ElemField[] = {{"", ser::FieldKind::U16, 0}};
const ser::FieldTable kU16ElemTable = {"U16Elem", kU16ElemField, 1};
const ser::ArrayOps kU16VecOps = {&kU16ElemTable, ser::vec_resize<std::vector<uint16_t>>,
                                  ser::vec_at<std::vector<uint16_t>>};

const ser::Field kU32ElemField[] = {{"", ser::FieldKind::U32, 0}};
const ser::FieldTable kU32ElemTable = {"U32Elem", kU32ElemField, 1};
const ser::ArrayOps kU32VecOps = {&kU32ElemTable, ser::vec_resize<std::vector<uint32_t>>,
                                  ser::vec_at<std::vector<uint32_t>>};

const ser::Field kU32VecElemField[] = {{"", ser::FieldKind::Array, 0, nullptr, &kU32VecOps}};
const ser::FieldTable kU32VecElemTable = {"U32VecElem", kU32VecElemField, 1};
const ser::ArrayOps kU32VecVecOps = {&kU32VecElemTable, ser::vec_resize<std::vector<std::vector<uint32_t>>>,
                                     ser::vec_at<std::vector<std::vector<uint32_t>>>};

const ser::Field kI32ElemField[] = {{"", ser::FieldKind::I32, 0}};
const ser::FieldTable kI32ElemTable = {"I32Elem", kI32ElemField, 1};
const ser::ArrayOps kI32VecOps = {&kI32ElemTable, ser::vec_resize<std::vector<int32_t>>,
                                  ser::vec_at<std::vector<int32_t>>};

const ser::Field kI32VecElemField[] = {{"", ser::FieldKind::Array, 0, nullptr, &kI32VecOps}};
const ser::FieldTable kI32VecElemTable = {"I32VecElem", kI32VecElemField, 1};
const ser::ArrayOps kI32VecVecOps = {&kI32VecElemTable, ser::vec_resize<std::vector<std::vector<int32_t>>>,
                                     ser::vec_at<std::vector<std::vector<int32_t>>>};

struct MatParamRaw {
    int32_t name_index = -1, index = 0, array_size = 0, type = 0, row_count = 4;
};
const ser::Field kMatParamFields[] = {
    RADICAL_SER_FIELD_OPT(MatParamRaw, "m_NameIndex", I32, name_index),
    RADICAL_SER_FIELD_OPT(MatParamRaw, "m_Index", I32, index),
    RADICAL_SER_FIELD_OPT(MatParamRaw, "m_ArraySize", I32, array_size),
    RADICAL_SER_FIELD_OPT(MatParamRaw, "m_Type", I32, type),
    RADICAL_SER_FIELD_OPT(MatParamRaw, "m_RowCount", I32, row_count),
};
const ser::FieldTable kMatParamTable = {"MatrixParameter", kMatParamFields, 5};
const ser::ArrayOps kMatParamVecOps = {&kMatParamTable, ser::vec_resize<std::vector<MatParamRaw>>,
                                       ser::vec_at<std::vector<MatParamRaw>>};

struct VecParamRaw {
    int32_t name_index = -1, index = 0, array_size = 0, type = 0, dim = 4;
};
const ser::Field kVecParamFields[] = {
    RADICAL_SER_FIELD_OPT(VecParamRaw, "m_NameIndex", I32, name_index),
    RADICAL_SER_FIELD_OPT(VecParamRaw, "m_Index", I32, index),
    RADICAL_SER_FIELD_OPT(VecParamRaw, "m_ArraySize", I32, array_size),
    RADICAL_SER_FIELD_OPT(VecParamRaw, "m_Type", I32, type),
    RADICAL_SER_FIELD_OPT(VecParamRaw, "m_Dim", I32, dim),
};
const ser::FieldTable kVecParamTable = {"VectorParameter", kVecParamFields, 5};
const ser::ArrayOps kVecParamVecOps = {&kVecParamTable, ser::vec_resize<std::vector<VecParamRaw>>,
                                       ser::vec_at<std::vector<VecParamRaw>>};

struct CBRaw {
    int32_t name_index = -1, size = 0;
    std::vector<MatParamRaw> matrix_params;
    std::vector<VecParamRaw> vector_params;
};
const ser::Field kCBFields[] = {
    RADICAL_SER_FIELD_OPT(CBRaw, "m_NameIndex", I32, name_index),
    RADICAL_SER_ARRAY_OPT(CBRaw, "m_MatrixParams", matrix_params, &kMatParamVecOps),
    RADICAL_SER_ARRAY_OPT(CBRaw, "m_VectorParams", vector_params, &kVecParamVecOps),
    RADICAL_SER_FIELD_OPT(CBRaw, "m_Size", I32, size),
};
const ser::FieldTable kCBTable = {"ConstantBuffer", kCBFields, 4};
const ser::ArrayOps kCBVecOps = {&kCBTable, ser::vec_resize<std::vector<CBRaw>>, ser::vec_at<std::vector<CBRaw>>};

struct CBBindRaw {
    int32_t name_index = -1, index = 0;
};
const ser::Field kCBBindFields[] = {
    RADICAL_SER_FIELD_OPT(CBBindRaw, "m_NameIndex", I32, name_index),
    RADICAL_SER_FIELD_OPT(CBBindRaw, "m_Index", I32, index),
};
const ser::FieldTable kCBBindTable = {"BufferBinding", kCBBindFields, 2};
const ser::ArrayOps kCBBindVecOps = {&kCBBindTable, ser::vec_resize<std::vector<CBBindRaw>>,
                                     ser::vec_at<std::vector<CBBindRaw>>};

struct TexParamRaw {
    int32_t name_index = -1, index = 0, sampler_index = -1, dim = 2;
};
const ser::Field kTexParamFields[] = {
    RADICAL_SER_FIELD_OPT(TexParamRaw, "m_NameIndex", I32, name_index),
    RADICAL_SER_FIELD_OPT(TexParamRaw, "m_Index", I32, index),
    RADICAL_SER_FIELD_OPT(TexParamRaw, "m_SamplerIndex", I32, sampler_index),
    RADICAL_SER_FIELD_OPT(TexParamRaw, "m_Dim", I32, dim),
};
const ser::FieldTable kTexParamTable = {"TextureParameter", kTexParamFields, 4};
const ser::ArrayOps kTexParamVecOps = {&kTexParamTable, ser::vec_resize<std::vector<TexParamRaw>>,
                                       ser::vec_at<std::vector<TexParamRaw>>};

struct SamplerRaw {
    uint32_t sampler = 0;
    int32_t bind_point = 0;
};
const ser::Field kSamplerFields[] = {
    RADICAL_SER_FIELD_OPT(SamplerRaw, "sampler", U32, sampler),
    RADICAL_SER_FIELD_OPT(SamplerRaw, "bindPoint", I32, bind_point),
};
const ser::FieldTable kSamplerTable = {"SamplerParameter", kSamplerFields, 2};
const ser::ArrayOps kSamplerVecOps = {&kSamplerTable, ser::vec_resize<std::vector<SamplerRaw>>,
                                      ser::vec_at<std::vector<SamplerRaw>>};

struct CommonParamsRaw {
    std::vector<CBRaw> cbs;
    std::vector<CBBindRaw> cb_bindings;
    std::vector<TexParamRaw> tex_params;
    std::vector<SamplerRaw> samplers;
};
const ser::Field kCommonParamsFields[] = {
    RADICAL_SER_ARRAY_OPT(CommonParamsRaw, "m_ConstantBuffers", cbs, &kCBVecOps),
    RADICAL_SER_ARRAY_OPT(CommonParamsRaw, "m_ConstantBufferBindings", cb_bindings, &kCBBindVecOps),
    RADICAL_SER_ARRAY_OPT(CommonParamsRaw, "m_TextureParams", tex_params, &kTexParamVecOps),
    RADICAL_SER_ARRAY_OPT(CommonParamsRaw, "m_Samplers", samplers, &kSamplerVecOps),
};
const ser::FieldTable kCommonParamsTable = {"SerializedProgramParameters", kCommonParamsFields, 4};

struct SubProgRaw {
    int32_t blob_index = -1;
    std::vector<uint16_t> keyword_indices;
    int32_t gpu_program_type = 0;
};
const ser::Field kSubProgFields[] = {
    RADICAL_SER_FIELD_OPT(SubProgRaw, "m_BlobIndex", I32, blob_index),
    RADICAL_SER_ARRAY_OPT(SubProgRaw, "m_KeywordIndices", keyword_indices, &kU16VecOps),
    RADICAL_SER_FIELD_OPT(SubProgRaw, "m_GpuProgramType", I32, gpu_program_type),
};
const ser::FieldTable kSubProgTable = {"SerializedPlayerSubProgram", kSubProgFields, 3};
const ser::ArrayOps kSubProgVecOps = {&kSubProgTable, ser::vec_resize<std::vector<SubProgRaw>>,
                                      ser::vec_at<std::vector<SubProgRaw>>};
const ser::Field kSubProgVecElemField[] = {{"", ser::FieldKind::Array, 0, nullptr, &kSubProgVecOps}};
const ser::FieldTable kSubProgVecElemTable = {"SubProgVecElem", kSubProgVecElemField, 1};
const ser::ArrayOps kSubProgVecVecOps = {&kSubProgVecElemTable,
                                         ser::vec_resize<std::vector<std::vector<SubProgRaw>>>,
                                         ser::vec_at<std::vector<std::vector<SubProgRaw>>>};

struct SubProg2020Raw {
    int32_t blob_index = -1;
    std::vector<uint16_t> global_keywords;
    std::vector<uint16_t> local_keywords;
    int32_t gpu_program_type = 0;
};
const ser::Field kSubProg2020Fields[] = {
    RADICAL_SER_FIELD_OPT(SubProg2020Raw, "m_BlobIndex", I32, blob_index),
    RADICAL_SER_ARRAY_OPT(SubProg2020Raw, "m_GlobalKeywordIndices", global_keywords, &kU16VecOps),
    RADICAL_SER_ARRAY_OPT(SubProg2020Raw, "m_LocalKeywordIndices", local_keywords, &kU16VecOps),
    RADICAL_SER_FIELD_OPT(SubProg2020Raw, "m_GpuProgramType", I32, gpu_program_type),
};
const ser::FieldTable kSubProg2020Table = {"SerializedSubProgram", kSubProg2020Fields, 4};
const ser::ArrayOps kSubProg2020VecOps = {&kSubProg2020Table, ser::vec_resize<std::vector<SubProg2020Raw>>,
                                          ser::vec_at<std::vector<SubProg2020Raw>>};

struct StageRaw {
    std::vector<std::vector<SubProgRaw>> player_subprograms;
    std::vector<std::vector<int32_t>> param_blob_indices;
    std::vector<SubProg2020Raw> subprograms;
    CommonParamsRaw common;
};
const ser::Field kStageFields[] = {
    RADICAL_SER_ARRAY_OPT(StageRaw, "m_PlayerSubPrograms", player_subprograms, &kSubProgVecVecOps),
    RADICAL_SER_ARRAY_OPT(StageRaw, "m_ParameterBlobIndices", param_blob_indices, &kI32VecVecOps),
    RADICAL_SER_ARRAY_OPT(StageRaw, "m_SubPrograms", subprograms, &kSubProg2020VecOps),
    RADICAL_SER_STRUCT_OPT(StageRaw, "m_CommonParameters", common, &kCommonParamsTable),
};
const ser::FieldTable kStageTable = {"SerializedProgram", kStageFields, 4};

struct PassStateRaw {
    std::string name;
    std::vector<TagPairRaw> tags;
    FloatValRaw src, dst, src_alpha, dst_alpha, op, op_alpha, col_mask;
    FloatValRaw ztest, zwrite, cull, zclip, offset_factor, offset_units;
    StencilOpRaw stencil_op, stencil_op_front, stencil_op_back;
    FloatValRaw stencil_ref;
    FloatValRaw stencil_read_mask{255.0f, {}};
    FloatValRaw stencil_write_mask{255.0f, {}};
};
const ser::Field kPassStateFields[] = {
    RADICAL_SER_FIELD_OPT(PassStateRaw, "m_Name", String, name),
    RADICAL_SER_ARRAY_OPT(PassStateRaw, "m_Tags.tags", tags, &kTagPairVecOps),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "rtBlend0.srcBlend", src, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "rtBlend0.destBlend", dst, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "rtBlend0.srcBlendAlpha", src_alpha, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "rtBlend0.destBlendAlpha", dst_alpha, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "rtBlend0.blendOp", op, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "rtBlend0.blendOpAlpha", op_alpha, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "rtBlend0.colMask", col_mask, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "zTest", ztest, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "zWrite", zwrite, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "culling", cull, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "zClip", zclip, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "offsetFactor", offset_factor, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "offsetUnits", offset_units, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "stencilOp", stencil_op, &kStencilOpTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "stencilOpFront", stencil_op_front, &kStencilOpTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "stencilOpBack", stencil_op_back, &kStencilOpTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "stencilRef", stencil_ref, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "stencilReadMask", stencil_read_mask, &kFloatValTable),
    RADICAL_SER_STRUCT_OPT(PassStateRaw, "stencilWriteMask", stencil_write_mask, &kFloatValTable),
};
const ser::FieldTable kPassStateTable = {"SerializedShaderState", kPassStateFields,
                                         sizeof kPassStateFields / sizeof kPassStateFields[0]};

struct PassRaw {
    std::vector<NameIdxRaw> name_indices;
    int32_t type = 0;
    PassStateRaw state;
    StageRaw prog_vertex, prog_fragment;
    std::string use_name, texture_name;
};
const ser::Field kPassFields[] = {
    RADICAL_SER_ARRAY_OPT(PassRaw, "m_NameIndices", name_indices, &kNameIdxVecOps),
    RADICAL_SER_FIELD_OPT(PassRaw, "m_Type", I32, type),
    RADICAL_SER_STRUCT_OPT(PassRaw, "m_State", state, &kPassStateTable),
    RADICAL_SER_STRUCT_OPT(PassRaw, "progVertex", prog_vertex, &kStageTable),
    RADICAL_SER_STRUCT_OPT(PassRaw, "progFragment", prog_fragment, &kStageTable),
    RADICAL_SER_FIELD_OPT(PassRaw, "m_UseName", String, use_name),
    RADICAL_SER_FIELD_OPT(PassRaw, "m_TextureName", String, texture_name),
};
const ser::FieldTable kPassTable = {"SerializedPass", kPassFields, sizeof kPassFields / sizeof kPassFields[0]};
const ser::ArrayOps kPassVecOps = {&kPassTable, ser::vec_resize<std::vector<PassRaw>>,
                                   ser::vec_at<std::vector<PassRaw>>};

struct SubShaderRaw {
    std::vector<PassRaw> passes;
    std::vector<TagPairRaw> tags;
    int32_t lod = 0;
};
const ser::Field kSubShaderFields[] = {
    RADICAL_SER_ARRAY_OPT(SubShaderRaw, "m_Passes", passes, &kPassVecOps),
    RADICAL_SER_ARRAY_OPT(SubShaderRaw, "m_Tags.tags", tags, &kTagPairVecOps),
    RADICAL_SER_FIELD_OPT(SubShaderRaw, "m_LOD", I32, lod),
};
const ser::FieldTable kSubShaderTable = {"SerializedSubShader", kSubShaderFields, 3};
const ser::ArrayOps kSubShaderVecOps = {&kSubShaderTable, ser::vec_resize<std::vector<SubShaderRaw>>,
                                        ser::vec_at<std::vector<SubShaderRaw>>};

struct ShaderRaw {
    std::string name, fallback;
    std::vector<PropRaw> props;
    std::vector<SubShaderRaw> subshaders;
    std::vector<std::string> keyword_names;
    std::vector<uint8_t> keyword_flags;
    std::vector<uint32_t> platforms;
    std::vector<std::vector<uint32_t>> offsets;
    std::vector<std::vector<uint32_t>> compressed_lengths;
    std::vector<std::vector<uint32_t>> decompressed_lengths;
    ser::BlobRef compressed_blob;
};
const ser::Field kShaderFields[] = {
    RADICAL_SER_FIELD_OPT(ShaderRaw, "m_ParsedForm.m_Name", String, name),
    RADICAL_SER_FIELD_OPT(ShaderRaw, "m_ParsedForm.m_FallbackName", String, fallback),
    RADICAL_SER_ARRAY_OPT(ShaderRaw, "m_ParsedForm.m_PropInfo.m_Props", props, &kPropVecOps),
    RADICAL_SER_ARRAY_OPT(ShaderRaw, "m_ParsedForm.m_SubShaders", subshaders, &kSubShaderVecOps),
    RADICAL_SER_ARRAY_OPT(ShaderRaw, "m_ParsedForm.m_KeywordNames", keyword_names, &kStringVecOps),
    RADICAL_SER_FIELD_OPT(ShaderRaw, "m_ParsedForm.m_KeywordFlags", Bytes, keyword_flags),
    RADICAL_SER_ARRAY_OPT(ShaderRaw, "platforms", platforms, &kU32VecOps),
    RADICAL_SER_ARRAY_OPT(ShaderRaw, "offsets", offsets, &kU32VecVecOps),
    RADICAL_SER_ARRAY_OPT(ShaderRaw, "compressedLengths", compressed_lengths, &kU32VecVecOps),
    RADICAL_SER_ARRAY_OPT(ShaderRaw, "decompressedLengths", decompressed_lengths, &kU32VecVecOps),
    RADICAL_SER_FIELD_OPT(ShaderRaw, "compressedBlob", BlobRef, compressed_blob),
};
const ser::FieldTable kShaderTable = {"Shader", kShaderFields, sizeof kShaderFields / sizeof kShaderFields[0]};

bool is_byte_like_node(const TypeTree& tree, uint32_t node) {
    if (node == ser::kNoNode) return false;
    const ser::TypeNode& n = tree.nodes[node];
    if (n.prim == ser::Prim::String || n.prim == ser::Prim::TypelessData) return true;
    if (!n.is_vector) return false;
    const uint32_t elem = tree.vector_element(node);
    if (elem == ser::kNoNode) return false;
    const ser::Prim ep = tree.nodes[elem].prim;
    return ep == ser::Prim::UInt8 || ep == ser::Prim::SInt8 || ep == ser::Prim::Char;
}

bool is_nested_vector_node(const TypeTree& tree, uint32_t node) {
    if (node == ser::kNoNode || !tree.nodes[node].is_vector) return false;
    const uint32_t elem = tree.vector_element(node);
    return elem != ser::kNoNode && tree.nodes[elem].is_vector;
}

bool is_int_vector_node(const TypeTree& tree, uint32_t node) {
    if (node == ser::kNoNode || !tree.nodes[node].is_vector) return false;
    const uint32_t elem = tree.vector_element(node);
    if (elem == ser::kNoNode) return false;
    const ser::Prim p = tree.nodes[elem].prim;
    return p == ser::Prim::UInt16 || p == ser::Prim::SInt16 || p == ser::Prim::UInt32 || p == ser::Prim::SInt32;
}

bool is_u2020_subprograms_node(const TypeTree& tree, uint32_t stage_node) {
    if (stage_node == ser::kNoNode) return false;
    if (is_nested_vector_node(tree, tree.find_child(stage_node, "m_PlayerSubPrograms"))) return false;
    const uint32_t sp = tree.find_child(stage_node, "m_SubPrograms");
    if (sp == ser::kNoNode || !tree.nodes[sp].is_vector) return false;
    const uint32_t elem = tree.vector_element(sp);
    if (elem == ser::kNoNode) return false;
    return is_int_vector_node(tree, tree.find_child(elem, "m_GlobalKeywordIndices")) &&
           is_int_vector_node(tree, tree.find_child(elem, "m_LocalKeywordIndices"));
}

bool tree_uses_u2020_subprograms(const TypeTree& tree) {
    const uint32_t pf = tree.find_child(0, "m_ParsedForm");
    if (pf == ser::kNoNode) return false;
    const uint32_t subs = tree.find_child(pf, "m_SubShaders");
    if (subs == ser::kNoNode || !tree.nodes[subs].is_vector) return false;
    const uint32_t sub_elem = tree.vector_element(subs);
    if (sub_elem == ser::kNoNode) return false;
    const uint32_t passes = tree.find_child(sub_elem, "m_Passes");
    if (passes == ser::kNoNode || !tree.nodes[passes].is_vector) return false;
    const uint32_t pass_elem = tree.vector_element(passes);
    if (pass_elem == ser::kNoNode) return false;
    const uint32_t pv = tree.find_child(pass_elem, "progVertex");
    const uint32_t pp = tree.find_child(pass_elem, "progFragment");
    return (pv != ser::kNoNode && is_u2020_subprograms_node(tree, pv)) ||
           (pp != ser::kNoNode && is_u2020_subprograms_node(tree, pp));
}

// True when the tree matches the compiled FieldTable layout: nested platform segment arrays,
// byte-like compressedBlob and m_KeywordFlags (if present), and either nested m_PlayerSubPrograms
// (Unity 2021+) or flat m_SubPrograms with global/local keyword indices (Unity 2019.3/2020.x).
bool can_use_shader_field_table(const TypeTree& tree) {
    if (tree.nodes.empty()) return false;
    if (!is_nested_vector_node(tree, tree.find_child(0, "offsets"))) return false;
    if (!is_nested_vector_node(tree, tree.find_child(0, "compressedLengths"))) return false;
    if (!is_nested_vector_node(tree, tree.find_child(0, "decompressedLengths"))) return false;
    if (!is_byte_like_node(tree, tree.find_child(0, "compressedBlob"))) return false;

    const uint32_t pf = tree.find_child(0, "m_ParsedForm");
    if (pf == ser::kNoNode) return false;
    const uint32_t kw_flags = tree.find_child(pf, "m_KeywordFlags");
    if (kw_flags != ser::kNoNode && !is_byte_like_node(tree, kw_flags)) return false;

    const uint32_t subs = tree.find_child(pf, "m_SubShaders");
    if (subs == ser::kNoNode || !tree.nodes[subs].is_vector) return false;
    const uint32_t sub_elem = tree.vector_element(subs);
    if (sub_elem == ser::kNoNode) return false;
    const uint32_t passes = tree.find_child(sub_elem, "m_Passes");
    if (passes == ser::kNoNode || !tree.nodes[passes].is_vector) return false;
    const uint32_t pass_elem = tree.vector_element(passes);
    if (pass_elem == ser::kNoNode) return false;

    const uint32_t pv = tree.find_child(pass_elem, "progVertex");
    const uint32_t pp = tree.find_child(pass_elem, "progFragment");
    if (pv == ser::kNoNode && pp == ser::kNoNode) return false;
    auto stage_ok = [&](uint32_t node) {
        return is_nested_vector_node(tree, tree.find_child(node, "m_PlayerSubPrograms")) ||
               is_u2020_subprograms_node(tree, node);
    };
    if (pv != ser::kNoNode && !stage_ok(pv)) return false;
    if (pp != ser::kNoNode && !stage_ok(pp)) return false;
    return true;
}

StateValue state_value_raw(const FloatValRaw& sv) {
    StateValue out;
    out.value = sv.val;
    if (!sv.name.empty() && sv.name != "<noninit>") out.prop = property_id(sv.name);
    return out;
}

StencilOpState stencil_op_raw(const StencilOpRaw& so) {
    StencilOpState out;
    out.pass = state_value_raw(so.pass);
    out.fail = state_value_raw(so.fail);
    out.zfail = state_value_raw(so.zfail);
    out.comp = state_value_raw(so.comp);
    return out;
}

std::map<std::string, std::string> tags_from_raw(const std::vector<TagPairRaw>& tags) {
    std::map<std::string, std::string> out;
    for (const TagPairRaw& p : tags) out[p.first] = p.second;
    return out;
}

struct BlobRangeSource {
    bool (*read)(void* ctx, uint64_t file_offset, void* dst, size_t len) = nullptr;
    void* ctx = nullptr;
};

bool read_blob_segments(const BlobRangeSource& src, const ser::BlobRef& blob_ref, const std::vector<uint32_t>& offs,
                        const std::vector<uint32_t>& clens, const std::vector<uint32_t>& dlens, ShaderBlob& out) {
    const size_t segs = offs.size();
    if (segs == 0 || clens.size() != segs || dlens.size() != segs || !src.read) return false;
    out.compressed.reserve(segs);
    for (size_t s = 0; s < segs; s++) {
        const uint64_t off = offs[s];
        const uint64_t cl = clens[s];
        const uint64_t dl = dlens[s];
        if (off > blob_ref.size || cl > blob_ref.size - off) return false;
        ShaderBlob::CompressedSeg cs;
        cs.data.resize(size_t(cl));
        if (cl > 0 && !src.read(src.ctx, blob_ref.file_offset + off, cs.data.data(), size_t(cl))) return false;
        cs.compressed_len = uint32_t(cl);
        cs.decompressed_len = uint32_t(dl);
        out.compressed.push_back(std::move(cs));
    }
    if (out.compressed.empty()) return false;
    return out.ensure_entries();
}

// Lazy blob initialization: records compressed segment metadata without copying compressedBlob when a
// SerializedFile is available (reading only the needed segments on demand) and defers segment-0 entry
// table decompression until a variant of this shader is actually materialized.
bool init_blob_lazy(const BlobRangeSource& src, ser::SerializedFile* file, const ser::BlobRef& blob_ref,
                    const std::vector<uint32_t>& offs, const std::vector<uint32_t>& clens,
                    const std::vector<uint32_t>& dlens, ShaderBlob& out) {
    const size_t segs = offs.size();
    if (segs == 0 || clens.size() != segs || dlens.size() != segs || (!file && !src.read)) return false;
    out.file = file;
    out.compressed.reserve(segs);
    for (size_t s = 0; s < segs; s++) {
        const uint64_t off = offs[s];
        const uint64_t cl = clens[s];
        const uint64_t dl = dlens[s];
        if (off > blob_ref.size || cl > blob_ref.size - off) return false;
        ShaderBlob::CompressedSeg cs;
        cs.file_offset = blob_ref.file_offset + off;
        cs.compressed_len = uint32_t(cl);
        cs.decompressed_len = uint32_t(dl);
        if (!file) {
            cs.data.resize(size_t(cl));
            if (cl > 0 && !src.read(src.ctx, cs.file_offset, cs.data.data(), size_t(cl))) return false;
        }
        out.compressed.push_back(std::move(cs));
    }
    return !out.compressed.empty();
}

// Lazy FieldTable for Vita (and unit tests): captures m_PlayerSubPrograms and m_ParameterBlobIndices as
// RawSpans without allocating thousands of SubProgRaw / vector<uint16_t> descriptors at load_shader() time.
struct StageLazyRaw {
    ser::BlobRef player_subprograms;
    ser::BlobRef param_blob_indices;
    CommonParamsRaw common;
};
const ser::Field kStageLazyFields[] = {
    RADICAL_SER_FIELD_OPT(StageLazyRaw, "m_PlayerSubPrograms", RawSpan, player_subprograms),
    RADICAL_SER_FIELD_OPT(StageLazyRaw, "m_ParameterBlobIndices", RawSpan, param_blob_indices),
    RADICAL_SER_STRUCT_OPT(StageLazyRaw, "m_CommonParameters", common, &kCommonParamsTable),
};
const ser::FieldTable kStageLazyTable = {"SerializedProgramLazy", kStageLazyFields, 3};

struct PassLazyRaw {
    std::vector<NameIdxRaw> name_indices;
    int32_t type = 0;
    PassStateRaw state;
    StageLazyRaw prog_vertex, prog_fragment;
    std::string use_name, texture_name;
};
const ser::Field kPassLazyFields[] = {
    RADICAL_SER_ARRAY_OPT(PassLazyRaw, "m_NameIndices", name_indices, &kNameIdxVecOps),
    RADICAL_SER_FIELD_OPT(PassLazyRaw, "m_Type", I32, type),
    RADICAL_SER_STRUCT_OPT(PassLazyRaw, "m_State", state, &kPassStateTable),
    RADICAL_SER_STRUCT_OPT(PassLazyRaw, "progVertex", prog_vertex, &kStageLazyTable),
    RADICAL_SER_STRUCT_OPT(PassLazyRaw, "progFragment", prog_fragment, &kStageLazyTable),
    RADICAL_SER_FIELD_OPT(PassLazyRaw, "m_UseName", String, use_name),
    RADICAL_SER_FIELD_OPT(PassLazyRaw, "m_TextureName", String, texture_name),
};
const ser::FieldTable kPassLazyTable = {"SerializedPassLazy", kPassLazyFields,
                                        sizeof kPassLazyFields / sizeof kPassLazyFields[0]};
const ser::ArrayOps kPassLazyVecOps = {&kPassLazyTable, ser::vec_resize<std::vector<PassLazyRaw>>,
                                       ser::vec_at<std::vector<PassLazyRaw>>};

struct SubShaderLazyRaw {
    std::vector<PassLazyRaw> passes;
    std::vector<TagPairRaw> tags;
    int32_t lod = 0;
};
const ser::Field kSubShaderLazyFields[] = {
    RADICAL_SER_ARRAY_OPT(SubShaderLazyRaw, "m_Passes", passes, &kPassLazyVecOps),
    RADICAL_SER_ARRAY_OPT(SubShaderLazyRaw, "m_Tags.tags", tags, &kTagPairVecOps),
    RADICAL_SER_FIELD_OPT(SubShaderLazyRaw, "m_LOD", I32, lod),
};
const ser::FieldTable kSubShaderLazyTable = {"SerializedSubShaderLazy", kSubShaderLazyFields, 3};
const ser::ArrayOps kSubShaderLazyVecOps = {&kSubShaderLazyTable, ser::vec_resize<std::vector<SubShaderLazyRaw>>,
                                            ser::vec_at<std::vector<SubShaderLazyRaw>>};

struct ShaderLazyRaw {
    std::string name, fallback;
    std::vector<PropRaw> props;
    std::vector<SubShaderLazyRaw> subshaders;
    std::vector<std::string> keyword_names;
    std::vector<uint8_t> keyword_flags;
    std::vector<uint32_t> platforms;
    std::vector<std::vector<uint32_t>> offsets;
    std::vector<std::vector<uint32_t>> compressed_lengths;
    std::vector<std::vector<uint32_t>> decompressed_lengths;
    ser::BlobRef compressed_blob;
};
const ser::Field kShaderLazyFields[] = {
    RADICAL_SER_FIELD_OPT(ShaderLazyRaw, "m_ParsedForm.m_Name", String, name),
    RADICAL_SER_FIELD_OPT(ShaderLazyRaw, "m_ParsedForm.m_FallbackName", String, fallback),
    RADICAL_SER_ARRAY_OPT(ShaderLazyRaw, "m_ParsedForm.m_PropInfo.m_Props", props, &kPropVecOps),
    RADICAL_SER_ARRAY_OPT(ShaderLazyRaw, "m_ParsedForm.m_SubShaders", subshaders, &kSubShaderLazyVecOps),
    RADICAL_SER_ARRAY_OPT(ShaderLazyRaw, "m_ParsedForm.m_KeywordNames", keyword_names, &kStringVecOps),
    RADICAL_SER_FIELD_OPT(ShaderLazyRaw, "m_ParsedForm.m_KeywordFlags", Bytes, keyword_flags),
    RADICAL_SER_ARRAY_OPT(ShaderLazyRaw, "platforms", platforms, &kU32VecOps),
    RADICAL_SER_ARRAY_OPT(ShaderLazyRaw, "offsets", offsets, &kU32VecVecOps),
    RADICAL_SER_ARRAY_OPT(ShaderLazyRaw, "compressedLengths", compressed_lengths, &kU32VecVecOps),
    RADICAL_SER_ARRAY_OPT(ShaderLazyRaw, "decompressedLengths", decompressed_lengths, &kU32VecVecOps),
    RADICAL_SER_FIELD_OPT(ShaderLazyRaw, "compressedBlob", BlobRef, compressed_blob),
};
const ser::FieldTable kShaderLazyTable = {"ShaderLazy", kShaderLazyFields,
                                          sizeof kShaderLazyFields / sizeof kShaderLazyFields[0]};

SubProgBinaryLayout detect_subprog_layout(const TypeTree& tree, uint32_t stage_node) {
    SubProgBinaryLayout out;
    const uint32_t psp = tree.find_child(stage_node, "m_PlayerSubPrograms");
    if (!is_nested_vector_node(tree, psp)) return out;
    const uint32_t tier_vec = tree.vector_element(psp);
    const uint32_t sp_elem = tree.vector_element(tier_vec);
    if (sp_elem == ser::kNoNode || tree.nodes[sp_elem].prim != ser::Prim::None || tree.nodes[sp_elem].is_vector)
        return out;
    out.elem_aligned = tree.nodes[sp_elem].aligned();

    std::vector<uint32_t> kids;
    for (uint32_t c = tree.first_child(sp_elem); c != ser::kNoNode; c = tree.next_sibling(sp_elem, c))
        kids.push_back(c);
    if (kids.size() != 3 && kids.size() != 4) return out;
    size_t idx = 0;
    {
        const uint32_t c = kids[idx++];
        const ser::TypeNode& n = tree.nodes[c];
        if (std::strcmp(tree.name(c), "m_BlobIndex") != 0 ||
            (n.prim != ser::Prim::UInt32 && n.prim != ser::Prim::SInt32))
            return out;
    }
    {
        const uint32_t c = kids[idx++];
        const ser::TypeNode& n = tree.nodes[c];
        if (std::strcmp(tree.name(c), "m_KeywordIndices") != 0 || !n.is_vector) return out;
        const uint32_t ke = tree.vector_element(c);
        if (ke == ser::kNoNode ||
            (tree.nodes[ke].prim != ser::Prim::UInt16 && tree.nodes[ke].prim != ser::Prim::SInt16))
            return out;
        if (!n.aligned() && !tree.vector_aligned(c)) return out;
    }
    if (kids.size() == 4) {
        const uint32_t c = kids[idx++];
        const ser::TypeNode& n = tree.nodes[c];
        if (std::strcmp(tree.name(c), "m_ShaderRequirements") != 0 ||
            (n.prim != ser::Prim::SInt64 && n.prim != ser::Prim::UInt64))
            return out;
        out.has_shader_requirements = true;
    }
    {
        const uint32_t c = kids[idx++];
        const ser::TypeNode& n = tree.nodes[c];
        if (std::strcmp(tree.name(c), "m_GpuProgramType") != 0) return out;
        if (n.prim == ser::Prim::SInt8 || n.prim == ser::Prim::UInt8) {
            out.gpu_type_size = 1;
        } else if (n.prim == ser::Prim::SInt32 || n.prim == ser::Prim::UInt32) {
            out.gpu_type_size = 4;
        } else {
            return out;
        }
        out.gpu_type_aligned = n.aligned();
    }
    const uint32_t pbi = tree.find_child(stage_node, "m_ParameterBlobIndices");
    if (pbi != ser::kNoNode) {
        if (!is_nested_vector_node(tree, pbi)) return out;
        const uint32_t ptier = tree.vector_element(pbi);
        const uint32_t pe = tree.vector_element(ptier);
        if (pe == ser::kNoNode ||
            (tree.nodes[pe].prim != ser::Prim::UInt32 && tree.nodes[pe].prim != ser::Prim::SInt32))
            return out;
    }
    out.valid = true;
    return out;
}

bool detect_shader_lazy_layouts(const TypeTree& tree, SubProgBinaryLayout& vs_out, SubProgBinaryLayout& ps_out) {
    vs_out = SubProgBinaryLayout{};
    ps_out = SubProgBinaryLayout{};
    if (!can_use_shader_field_table(tree)) return false;
    const uint32_t pf = tree.find_child(0, "m_ParsedForm");
    const uint32_t subs = tree.find_child(pf, "m_SubShaders");
    const uint32_t sub_elem = tree.vector_element(subs);
    const uint32_t passes = tree.find_child(sub_elem, "m_Passes");
    const uint32_t pass_elem = tree.vector_element(passes);
    const uint32_t pv = tree.find_child(pass_elem, "progVertex");
    const uint32_t pp = tree.find_child(pass_elem, "progFragment");
    if (pv != ser::kNoNode) {
        vs_out = detect_subprog_layout(tree, pv);
        if (!vs_out.valid) return false;
    }
    if (pp != ser::kNoNode) {
        ps_out = detect_subprog_layout(tree, pp);
        if (!ps_out.valid) return false;
    }
    return true;
}

// Walks raw m_PlayerSubPrograms bytes and stops on the first matching D3D11 entry.
bool lazy_raw_has_d3d11(const std::vector<uint8_t>& raw, const SubProgBinaryLayout& lay, bool big_endian,
                        gfx::Stage stage) {
    if (raw.empty() || !lay.valid) return false;
    ser::ByteReader r(raw.data(), raw.size(), big_endian);
    const int32_t tiers = r.i32();
    if (!r.ok() || tiers < 0) return false;
    for (int32_t t = 0; t < tiers; t++) {
        const int32_t count = r.i32();
        if (!r.ok() || count < 0) return false;
        for (int32_t i = 0; i < count; i++) {
            (void)r.u32();  // m_BlobIndex
            const int32_t kws = r.i32();
            if (!r.ok() || kws < 0) return false;
            r.skip(size_t(kws) * 2);
            r.align(4);
            if (lay.has_shader_requirements) r.skip(8);
            const int gpu_type = (lay.gpu_type_size == 1) ? int(r.i8()) : int(r.i32());
            if (!r.ok()) return false;
            if (lay.gpu_type_aligned || lay.elem_aligned) r.align(4);
            if (is_d3d11_type(gpu_type, stage)) return true;
        }
        r.align(4);
    }
    return false;
}

int32_t lazy_lookup_param_blob_index(const std::vector<uint8_t>& raw, bool big_endian, uint32_t tier, uint32_t index) {
    if (raw.empty()) return -1;
    ser::ByteReader r(raw.data(), raw.size(), big_endian);
    const int32_t tiers = r.i32();
    if (!r.ok() || tiers < 0 || tier >= uint32_t(tiers)) return -1;
    for (uint32_t t = 0; t <= tier; t++) {
        const int32_t count = r.i32();
        if (!r.ok() || count < 0) return -1;
        if (t < tier) {
            r.skip(size_t(count) * 4);
            r.align(4);
        } else {
            if (index >= uint32_t(count)) return -1;
            r.skip(size_t(index) * 4);
            const int32_t val = r.i32();
            return r.ok() ? val : -1;
        }
    }
    return -1;
}

std::shared_ptr<StageCommonParams> parse_common_raw(const CommonParamsRaw& common,
                                                    const std::unordered_map<int32_t, std::string>& names);

void init_stage_lazy(const StageLazyRaw& prog, const SubProgBinaryLayout& lay, bool big_endian, gfx::Stage stage,
                     const BlobRangeSource& src, const std::shared_ptr<const ShaderBlob>& blob,
                     const std::unordered_map<int32_t, std::string>& names, const std::string& shader, int pass,
                     bool pass_straight_alpha, bool is_prepass_final, StageProgram& out) {
    if (!lay.valid || prog.player_subprograms.size == 0 || !src.read) return;
    auto tbl = std::make_shared<StageProgram::LazyTable>();
    tbl->raw_subprogs.resize(prog.player_subprograms.size);
    if (!src.read(src.ctx, prog.player_subprograms.file_offset, tbl->raw_subprogs.data(), tbl->raw_subprogs.size()))
        return;
    if (prog.param_blob_indices.size > 0) {
        tbl->raw_param_indices.resize(prog.param_blob_indices.size);
        if (!src.read(src.ctx, prog.param_blob_indices.file_offset, tbl->raw_param_indices.data(),
                      tbl->raw_param_indices.size())) {
            tbl->raw_param_indices.clear();
        }
    }
    tbl->layout = lay;
    tbl->big_endian = big_endian;
    tbl->has_d3d11 = lazy_raw_has_d3d11(tbl->raw_subprogs, lay, big_endian, stage);
    if (!tbl->has_d3d11) return;
    tbl->blob = blob;
    tbl->common = parse_common_raw(prog.common, names);
    tbl->stage = stage;
    tbl->shader = shader;
    tbl->pass = pass;
    tbl->pass_straight_alpha = pass_straight_alpha;
    tbl->pass_is_prepass_final = is_prepass_final;
    out.lazy = std::move(tbl);
}

bool state_value_active(const StateValue& sv) { return sv.prop >= 0 || sv.value != 0.0f; }

bool stencil_op_active(const StencilOpState& so) {
    return state_value_active(so.comp) || state_value_active(so.pass) || state_value_active(so.fail) ||
           state_value_active(so.zfail);
}

bool pass_has_stencil(const PassState& st) {
    return stencil_op_active(st.stencil_op) || stencil_op_active(st.stencil_op_front) ||
           stencil_op_active(st.stencil_op_back) || state_value_active(st.stencil_ref);
}

void fill_pass_state_raw(PassStateRaw& src, ShaderPass& pass) {
    pass.name = std::move(src.name);
    pass.tags = tags_from_raw(src.tags);
    pass.state.src = state_value_raw(src.src);
    pass.state.dst = state_value_raw(src.dst);
    pass.state.src_alpha = state_value_raw(src.src_alpha);
    pass.state.dst_alpha = state_value_raw(src.dst_alpha);
    pass.state.op = state_value_raw(src.op);
    pass.state.op_alpha = state_value_raw(src.op_alpha);
    pass.state.col_mask = state_value_raw(src.col_mask);
    pass.state.ztest = state_value_raw(src.ztest);
    pass.state.zwrite = state_value_raw(src.zwrite);
    pass.state.cull = state_value_raw(src.cull);
    pass.state.zclip = state_value_raw(src.zclip);
    pass.state.offset_factor = state_value_raw(src.offset_factor);
    pass.state.offset_units = state_value_raw(src.offset_units);
    pass.state.stencil_op = stencil_op_raw(src.stencil_op);
    pass.state.stencil_op_front = stencil_op_raw(src.stencil_op_front);
    pass.state.stencil_op_back = stencil_op_raw(src.stencil_op_back);
    pass.state.stencil_ref = state_value_raw(src.stencil_ref);
    pass.state.stencil_read_mask = state_value_raw(src.stencil_read_mask);
    pass.state.stencil_write_mask = state_value_raw(src.stencil_write_mask);
    pass.state.has_stencil = pass_has_stencil(pass.state);
}

void finalize_shader_queue(ShaderData& data) {
    if (const SubShader* a = data.active()) {
        const std::string* q = find_tag(a->tags, "Queue");
        if (!q && !a->passes.empty()) q = find_tag(a->passes[0].tags, "Queue");
        if (q) data.render_queue = parse_queue(*q);
        data.ok = true;
    }
}

void log_loaded_shader_variants(const ShaderData& data) {
    size_t variants = 0, passes = 0;
    for (const SubShader& s : data.subshaders)
        for (const ShaderPass& p : s.passes) {
            passes++;
            variants += p.vs.variants.size() + p.ps.variants.size();
            if (p.vs.variants.empty() && p.vs.lazy) variants += p.vs.lazy->compact_entries.size();
            if (p.ps.variants.empty() && p.ps.lazy) variants += p.ps.lazy->compact_entries.size();
        }
    RLOG("shader", "loaded %s: %zu subshader(s), %zu pass(es), %zu D3D11 program(s) (lazy), queue %d%s",
         data.name.c_str(), data.subshaders.size(), passes, variants, data.render_queue,
         data.ok ? "" : " (nothing drawable)");
}

bool tree_has_keyword_space(const TypeTree& tree) {
    const uint32_t pf = tree.find_child(0, "m_ParsedForm");
    return pf != ser::kNoNode && tree.find_child(pf, "m_KeywordNames") != ser::kNoNode;
}

template <class RawT, class InitBlobFn, class InitStagesFn>
std::shared_ptr<ShaderData> build_shader_from_raw_impl(RawT& raw, bool has_keyword_space, const char* blob_err,
                                                       InitBlobFn&& init_blob, InitStagesFn&& init_stages) {
    auto data = std::make_shared<ShaderData>();
    data->name = std::move(raw.name);
    data->fallback = std::move(raw.fallback);
    data->properties.reserve(raw.props.size());
    for (PropRaw& p : raw.props) {
        ShaderProperty sp;
        sp.name = std::move(p.name);
        sp.prop = property_id(sp.name);
        sp.type = p.type;
        sp.flags = p.flags;
        sp.def[0] = p.def0;
        sp.def[1] = p.def1;
        sp.def[2] = p.def2;
        sp.def[3] = p.def3;
        sp.default_texture = std::move(p.def_tex_name);
        sp.tex_dim = p.def_tex_dim;
        data->properties.push_back(std::move(sp));
    }
    data->build_property_index();
    data->keyword_names = std::move(raw.keyword_names);
    data->keyword_flags = std::move(raw.keyword_flags);
    data->has_keyword_space = has_keyword_space;

    int platform_index = -1;
    for (size_t i = 0; i < raw.platforms.size(); i++)
        if (raw.platforms[i] == 4) platform_index = int(i);  // ShaderCompilerPlatform D3D11
    auto blob = std::make_shared<ShaderBlob>();
    if (platform_index < 0) {
        RWARN("shader", "%s: no D3D11 programs", data->name.c_str());
    } else if (size_t(platform_index) >= raw.offsets.size() ||
               size_t(platform_index) >= raw.compressed_lengths.size() ||
               size_t(platform_index) >= raw.decompressed_lengths.size() ||
               !init_blob(size_t(platform_index), *blob)) {
        RWARN("shader", "%s: %s", data->name.c_str(), blob_err);
        platform_index = -1;
    }

    data->subshaders.reserve(raw.subshaders.size());
    for (auto& ss : raw.subshaders) {
        SubShader sub;
        sub.tags = tags_from_raw(ss.tags);
        sub.lod = ss.lod;
        sub.passes.reserve(ss.passes.size());
        for (size_t pi = 0; pi < ss.passes.size(); pi++) {
            auto& p = ss.passes[pi];
            ShaderPass pass;
            pass.type = p.type;
            pass.use_name = std::move(p.use_name);
            if (pass.type == 2) pass.grab_name = std::move(p.texture_name);
            fill_pass_state_raw(p.state, pass);
            if (platform_index >= 0 && pass.type == 0) {
                std::unordered_map<int32_t, std::string> names;
                names.reserve(p.name_indices.size());
                for (NameIdxRaw& ni : p.name_indices) names[ni.second] = std::move(ni.first);
                const bool straight = pass_uses_straight_alpha(pass.state);
                const bool prepass_final = pass_is_prepass_final(pass.tags);
                init_stages(*data, p, int(pi), blob, names, straight, prepass_final, pass);
            }
            sub.passes.push_back(std::move(pass));
        }
        data->subshaders.push_back(std::move(sub));
    }
    finalize_shader_queue(*data);
    return data;
}

std::shared_ptr<ShaderData> build_shader_from_raw_lazy(const BlobRangeSource& src, ser::SerializedFile* file,
                                                       bool big_endian, const SubProgBinaryLayout& vs_lay,
                                                       const SubProgBinaryLayout& ps_lay, ShaderLazyRaw& raw,
                                                       bool has_keyword_space) {
    auto data = build_shader_from_raw_impl(
        raw, has_keyword_space, "D3D11 blob metadata invalid",
        [&](size_t plat, ShaderBlob& blob) {
            return init_blob_lazy(src, file, raw.compressed_blob, raw.offsets[plat], raw.compressed_lengths[plat],
                                  raw.decompressed_lengths[plat], blob);
        },
        [&](const ShaderData& d, const PassLazyRaw& p, int pi, const std::shared_ptr<const ShaderBlob>& blob,
            const std::unordered_map<int32_t, std::string>& names, bool straight, bool prepass_final,
            ShaderPass& pass) {
            init_stage_lazy(p.prog_vertex, vs_lay, big_endian, gfx::Stage::Vertex, src, blob, names, d.name, pi,
                            straight, prepass_final, pass.vs);
            init_stage_lazy(p.prog_fragment, ps_lay, big_endian, gfx::Stage::Fragment, src, blob, names, d.name, pi,
                            straight, prepass_final, pass.ps);
        });
    size_t passes = 0, raw_bytes = 0;
    for (const SubShader& s : data->subshaders)
        for (const ShaderPass& p : s.passes) {
            passes++;
            if (p.vs.lazy) raw_bytes += p.vs.lazy->raw_subprogs.size() + p.vs.lazy->raw_param_indices.size();
            if (p.ps.lazy) raw_bytes += p.ps.lazy->raw_subprogs.size() + p.ps.lazy->raw_param_indices.size();
        }
    RLOG("shader", "loaded %s: %zu subshader(s), %zu pass(es), lazy descriptors (%.1f KiB), queue %d%s",
         data->name.c_str(), data->subshaders.size(), passes, double(raw_bytes) / 1024.0, data->render_queue,
         data->ok ? "" : " (nothing drawable)");
    return data;
}

std::shared_ptr<StageCommonParams> parse_common_raw(const CommonParamsRaw& common,
                                                    const std::unordered_map<int32_t, std::string>& names) {
    auto out = std::make_shared<StageCommonParams>();
    auto name_of = [&](int32_t idx) -> std::string {
        auto it = names.find(idx);
        return it == names.end() ? std::string() : it->second;
    };
    out->cbs.reserve(common.cbs.size());
    for (const CBRaw& c : common.cbs) {
        std::string name = name_of(c.name_index);
        CBLayout* target = nullptr;
        for (CBLayout& cb : out->cbs)
            if (cb.name == name) target = &cb;
        if (!target) {
            out->cbs.emplace_back();
            target = &out->cbs.back();
            target->name = name;
            target->prop = property_id(name);
        }
        target->size = std::max(target->size, int(c.size));
        target->params.reserve(target->params.size() + c.matrix_params.size() + c.vector_params.size());
        for (const MatParamRaw& m : c.matrix_params) {
            CBParam p;
            p.name = name_of(m.name_index);
            p.prop = property_id(p.name);
            p.offset = m.index;
            p.array_size = m.array_size;
            p.type = m.type;
            p.rows = p.columns = m.row_count;
            p.matrix = true;
            target->params.push_back(std::move(p));
        }
        for (const VecParamRaw& v : c.vector_params) {
            CBParam p;
            p.name = name_of(v.name_index);
            p.prop = property_id(p.name);
            p.offset = v.index;
            p.array_size = v.array_size;
            p.type = v.type;
            p.rows = v.dim;
            target->params.push_back(std::move(p));
        }
    }
    out->cb_bindings.reserve(common.cb_bindings.size());
    for (const CBBindRaw& b : common.cb_bindings) out->cb_bindings.push_back({name_of(b.name_index), b.index});
    out->textures.reserve(common.tex_params.size());
    for (const TexParamRaw& tp : common.tex_params) {
        TexBinding t;
        t.name = name_of(tp.name_index);
        t.prop = property_id(t.name);
        t.slot = tp.index;
        t.sampler_slot = tp.sampler_index;
        t.dim = tp.dim;
        out->textures.push_back(std::move(t));
    }
    out->samplers.reserve(common.samplers.size());
    for (const SamplerRaw& sr : common.samplers) out->samplers.push_back({sr.bind_point, sr.sampler});
    return out;
}

void read_stage_raw_2020_lazy(const StageRaw& prog, gfx::Stage stage, const std::shared_ptr<const ShaderBlob>& blob,
                              const std::unordered_map<int32_t, std::string>& names, const std::string& shader, int pass,
                              ShaderData& data, std::unordered_map<std::string, uint16_t>& kw_index,
                              bool pass_straight_alpha, bool is_prepass_final, StageProgram& out) {
    if (prog.subprograms.empty()) return;
    auto tbl = std::make_shared<StageProgram::LazyTable>();
    tbl->inline_params = true;
    std::set<std::vector<uint16_t>> seen_keywords;
    std::vector<uint16_t> kw;
    auto add_kws = [&](const std::vector<uint16_t>& indices, bool local) {
        for (uint16_t ni : indices) {
            auto it = names.find(int32_t(ni));
            if (it == names.end()) continue;
            auto kit = kw_index.find(it->second);
            uint16_t id = 0;
            if (kit != kw_index.end()) {
                id = kit->second;
            } else {
                if (data.keyword_names.size() > UINT16_MAX) continue;
                id = uint16_t(data.keyword_names.size());
                if (data.keyword_flags.size() < data.keyword_names.size())
                    data.keyword_flags.resize(data.keyword_names.size(), 0);
                data.keyword_names.push_back(it->second);
                data.keyword_flags.push_back(local ? 1 : 0);
                kw_index.emplace(it->second, id);
            }
            kw.push_back(id);
        }
    };
    tbl->compact_entries.reserve(prog.subprograms.size());
    for (const SubProg2020Raw& sp : prog.subprograms) {
        if (!is_d3d11_type(sp.gpu_program_type, stage)) continue;
        if (sp.blob_index < 0) continue;
        kw.clear();
        kw.reserve(sp.global_keywords.size() + sp.local_keywords.size());
        add_kws(sp.global_keywords, false);
        add_kws(sp.local_keywords, true);
        std::sort(kw.begin(), kw.end());
        if (!seen_keywords.insert(kw).second) continue;
        StageProgram::LazyTable::CompactEntry ce;
        ce.blob_index = sp.blob_index;
        ce.kw_offset = uint32_t(tbl->compact_kws.size());
        ce.kw_count = uint16_t(std::min<size_t>(kw.size(), UINT16_MAX));
        ce.gpu_program_type = int8_t(sp.gpu_program_type);
        tbl->compact_kws.insert(tbl->compact_kws.end(), kw.begin(), kw.begin() + ce.kw_count);
        tbl->compact_entries.push_back(ce);
    }
    if (tbl->compact_entries.empty()) return;
    tbl->compact_entries.shrink_to_fit();
    tbl->compact_kws.shrink_to_fit();
    tbl->has_d3d11 = true;
    tbl->blob = blob;
    tbl->common = parse_common_raw(prog.common, names);
    tbl->stage = stage;
    tbl->shader = shader;
    tbl->pass = pass;
    tbl->pass_straight_alpha = pass_straight_alpha;
    tbl->pass_is_prepass_final = is_prepass_final;
    out.lazy = std::move(tbl);
}

void read_stage_raw(const StageRaw& prog, gfx::Stage stage, const std::shared_ptr<const ShaderBlob>& blob,
                    const std::unordered_map<int32_t, std::string>& names, const std::string& shader, int pass,
                    const char* what, ShaderData& data, std::unordered_map<std::string, uint16_t>& kw_index,
                    bool is_u2020, bool pass_straight_alpha, bool is_prepass_final, StageProgram& out) {
    if (is_u2020) {
        read_stage_raw_2020_lazy(prog, stage, blob, names, shader, pass, data, kw_index, pass_straight_alpha,
                                 is_prepass_final, out);
        return;
    }
    if (!blob->ensure_entries()) return;
    const std::vector<std::string>& keyword_names = data.keyword_names;
    std::shared_ptr<StageCommonParams> common = parse_common_raw(prog.common, names);
    std::set<std::vector<uint16_t>> seen_keywords;
    for (size_t t = 0; t < prog.player_subprograms.size(); t++) {
        const auto& list = prog.player_subprograms[t];
        const bool has_params = t < prog.param_blob_indices.size();
        for (size_t i = 0; i < list.size(); i++) {
            const SubProgRaw& sp = list[i];
            if (!is_d3d11_type(sp.gpu_program_type, stage)) continue;
            ProgramVariant pv;
            pv.gpu_program_type = sp.gpu_program_type;
            pv.keywords = sp.keyword_indices;
            std::sort(pv.keywords.begin(), pv.keywords.end());
            if (!seen_keywords.insert(pv.keywords).second) continue;
            if (sp.blob_index < 0 || size_t(sp.blob_index) >= blob->entries.size()) {
                RWARN("shader", "%s: subprogram blob entry %d missing", what, sp.blob_index);
                continue;
            }
            auto def = std::make_shared<ProgramVariant::Deferred>();
            def->blob = blob;
            def->common = common;
            def->blob_index = sp.blob_index;
            def->param_blob_index = (has_params && i < prog.param_blob_indices[t].size())
                                        ? prog.param_blob_indices[t][i]
                                        : -1;
            def->stage = stage;
            def->shader = shader;
            def->pass = pass;
            def->pass_straight_alpha = pass_straight_alpha;
            def->pass_is_prepass_final = is_prepass_final;
            def->keyword_names.reserve(pv.keywords.size());
            for (uint16_t k : pv.keywords)
                if (k < keyword_names.size()) def->keyword_names.push_back(keyword_names[k]);
            pv.deferred = std::move(def);
            pv.materialized = false;
            out.variants.push_back(std::move(pv));
        }
    }
}

std::shared_ptr<ShaderData> build_shader_from_raw(const BlobRangeSource& blob_src, ShaderRaw& raw,
                                                  bool has_keyword_space, bool is_u2020,
                                                  ser::SerializedFile* file = nullptr) {
    std::unordered_map<std::string, uint16_t> kw_index;
    auto data = build_shader_from_raw_impl(
        raw, has_keyword_space, "D3D11 blob does not decompress",
        [&](size_t plat, ShaderBlob& blob) {
            if (file || is_u2020) {
                return init_blob_lazy(blob_src, file, raw.compressed_blob, raw.offsets[plat],
                                      raw.compressed_lengths[plat], raw.decompressed_lengths[plat], blob);
            }
            return read_blob_segments(blob_src, raw.compressed_blob, raw.offsets[plat], raw.compressed_lengths[plat],
                                      raw.decompressed_lengths[plat], blob);
        },
        [&](ShaderData& d, const PassRaw& p, int pi, const std::shared_ptr<const ShaderBlob>& blob,
            const std::unordered_map<int32_t, std::string>& names, bool straight, bool prepass_final,
            ShaderPass& pass) {
            if (kw_index.empty() && !d.keyword_names.empty()) {
                kw_index.reserve(d.keyword_names.size());
                for (size_t k = 0; k < d.keyword_names.size() && k <= UINT16_MAX; k++)
                    kw_index.emplace(d.keyword_names[k], uint16_t(k));
            }
            std::string what = d.name + " pass " + std::to_string(pi);
            read_stage_raw(p.prog_vertex, gfx::Stage::Vertex, blob, names, d.name, pi, what.c_str(), d, kw_index,
                           is_u2020, straight, prepass_final, pass.vs);
            read_stage_raw(p.prog_fragment, gfx::Stage::Fragment, blob, names, d.name, pi, what.c_str(), d, kw_index,
                           is_u2020, straight, prepass_final, pass.ps);
        });
    log_loaded_shader_variants(*data);
    return data;
}

struct MemBlobCtx {
    const uint8_t* data;
    size_t size;
};

BlobRangeSource mem_blob_source(MemBlobCtx& ctx) {
    return {[](void* p, uint64_t off, void* dst, size_t len) {
                auto* c = static_cast<MemBlobCtx*>(p);
                if (off > c->size || len > c->size - off) return false;
                if (len) std::memcpy(dst, c->data + off, len);
                return true;
            },
            &ctx};
}

BlobRangeSource file_blob_source(ser::SerializedFile* file) {
    return {[](void* p, uint64_t off, void* dst, size_t len) {
                return static_cast<const serialize::SerializedFile*>(p)->read_range(off, dst, len);
            },
            file};
}

}  // namespace

bool shader_uses_field_table(const serialize::TypeTree& tree) { return can_use_shader_field_table(tree); }

bool shader_uses_lazy_descriptors(const serialize::TypeTree& tree) {
    SubProgBinaryLayout vs, ps;
    return detect_shader_lazy_layouts(tree, vs, ps);
}

std::shared_ptr<ShaderData> load_shader_bytes_lazy(const serialize::TypeTree& tree, const uint8_t* data, size_t size,
                                                   bool big_endian) {
    if (!data && size > 0) return std::make_shared<ShaderData>();
    SubProgBinaryLayout vs_lay, ps_lay;
    if (detect_shader_lazy_layouts(tree, vs_lay, ps_lay)) {
        if (auto prog = ser::Program::compile(tree, kShaderLazyTable, nullptr)) {
            ser::ByteReader r(data, size, big_endian);
            ShaderLazyRaw raw;
            if (prog->run(r, &raw, 0)) {
                MemBlobCtx ctx{data, size};
                return build_shader_from_raw_lazy(mem_blob_source(ctx), nullptr, big_endian, vs_lay, ps_lay, raw,
                                                  tree_has_keyword_space(tree));
            }
        }
    }
    return load_shader_bytes(tree, data, size, big_endian);
}

std::shared_ptr<ShaderData> load_shader_bytes(const serialize::TypeTree& tree, const uint8_t* data, size_t size,
                                              bool big_endian) {
    if (!data && size > 0) return std::make_shared<ShaderData>();
    if (can_use_shader_field_table(tree)) {
        if (auto prog = ser::Program::compile(tree, kShaderTable, nullptr)) {
            ser::ByteReader r(data, size, big_endian);
            ShaderRaw raw;
            if (prog->run(r, &raw, 0)) {
                MemBlobCtx ctx{data, size};
                return build_shader_from_raw(mem_blob_source(ctx), raw, tree_has_keyword_space(tree),
                                             tree_uses_u2020_subprograms(tree));
            }
        }
    }
    ser::ByteReader r(data, size, big_endian);
    Value value;
    if (!ser::walk(tree, r, value).ok) return std::make_shared<ShaderData>();
    return load_shader_value(tree, value);
}

namespace {
std::shared_ptr<ShaderData> load_shader_impl(serialize::AssetDatabase& db, serialize::ObjectHandle h);
}  // namespace

std::shared_ptr<ShaderData> load_shader(serialize::AssetDatabase& db, serialize::ObjectHandle h) {
    std::shared_ptr<ShaderData> d = load_shader_impl(db, h);
    if (d) {
        d->source = serialize::ObjectRef::from(h);
        if (h && h.file) {
            const std::string& fn = h.file->name();
            d->from_unity_builtin_resources =
                (strcasecmp(fn.c_str(), "Resources/unity default resources") == 0 ||
                 strcasecmp(fn.c_str(), "Resources/unity_builtin_extra") == 0);
        }
    }
    return d;
}

namespace {
std::shared_ptr<ShaderData> load_shader_impl(serialize::AssetDatabase& db, serialize::ObjectHandle h) {
    if (!h) return std::make_shared<ShaderData>();
    const TypeTree* tree = h.file->layout(*h.info).tree;
#ifdef __vita__
    if (shader_prewarm_postfx_enabled() && tree) {
        SubProgBinaryLayout vs_lay, ps_lay;
        if (detect_shader_lazy_layouts(*tree, vs_lay, ps_lay)) {
            ShaderLazyRaw raw;
            if (db.load_into(h, kShaderLazyTable, &raw)) {
                return build_shader_from_raw_lazy(file_blob_source(h.file), h.file, h.file->big_endian(), vs_lay,
                                                  ps_lay, raw, tree_has_keyword_space(*tree));
            }
            RWARN("shader", "%s path id %lld: lazy FieldTable load failed; falling back to standard loader",
                  h.file->name().c_str(), (long long)h.info->path_id);
        }
    }
#endif
    if (tree && can_use_shader_field_table(*tree)) {
        ShaderRaw raw;
        if (db.load_into(h, kShaderTable, &raw)) {
            return build_shader_from_raw(file_blob_source(h.file), raw, tree_has_keyword_space(*tree),
                                         tree_uses_u2020_subprograms(*tree), h.file);
        }
        RWARN("shader", "%s path id %lld: FieldTable load failed; falling back to Value walker",
              h.file->name().c_str(), (long long)h.info->path_id);
    }
    Value value;
    serialize::WalkResult wr = db.walk(h, value);
    if (!wr.ok) {
        RWARN("shader", "%s path id %lld: %s", h.file->name().c_str(), (long long)h.info->path_id, wr.error.c_str());
        return std::make_shared<ShaderData>();
    }
    if (!tree) return std::make_shared<ShaderData>();
    return load_shader_value(*tree, value);
}
}  // namespace

std::shared_ptr<ShaderData> load_shader_value(const serialize::TypeTree& tree, const serialize::Value& value) {
    auto data = std::make_shared<ShaderData>();
    V root{&tree, &value};
    V pf = root["m_ParsedForm"];
    data->name = pf["m_Name"].s();
    data->fallback = pf["m_FallbackName"].s();
    V props = pf["m_PropInfo"]["m_Props"];
    for (size_t i = 0; i < props.size(); i++) {
        V p = props.at(i);
        ShaderProperty sp;
        sp.name = p["m_Name"].s();
        sp.prop = property_id(sp.name);
        sp.type = int(p["m_Type"].i());
        sp.flags = uint32_t(p["m_Flags"].i());
        const char* dv[4] = {"m_DefValue[0]", "m_DefValue[1]", "m_DefValue[2]", "m_DefValue[3]"};
        for (int k = 0; k < 4; k++) sp.def[k] = float(p[dv[k]].f());
        sp.default_texture = p["m_DefTexture"]["m_DefaultName"].s();
        sp.tex_dim = int(p["m_DefTexture"]["m_TexDim"].i(2));
        data->properties.push_back(sp);
    }
    data->build_property_index();
    V kws = pf["m_KeywordNames"];
    data->has_keyword_space = bool(kws);
    for (size_t i = 0; i < kws.size(); i++) data->keyword_names.push_back(kws.at(i).s());
    V kwflags = pf["m_KeywordFlags"];
    if (kwflags.v && kwflags.v->kind == Value::Kind::Bytes) {
        data->keyword_flags.reserve(kwflags.v->s.size());
        for (unsigned char c : kwflags.v->s) data->keyword_flags.push_back(uint8_t(c));
    } else {
        for (size_t i = 0; i < kwflags.size(); i++) data->keyword_flags.push_back(uint8_t(kwflags.at(i).i()));
    }

    int platform_index = -1;
    V platforms = root["platforms"];
    for (size_t i = 0; i < platforms.size(); i++)
        if (platforms.at(i).i() == 4) platform_index = int(i);  // ShaderCompilerPlatform D3D11
    auto blob = std::make_shared<ShaderBlob>();
    if (platform_index < 0) {
        RWARN("shader", "%s: no D3D11 programs", data->name.c_str());
    } else if (!read_blob(root, platform_index, *blob)) {
        RWARN("shader", "%s: D3D11 blob does not decompress", data->name.c_str());
        platform_index = -1;
    }

    V subs = pf["m_SubShaders"];
    for (size_t s = 0; s < subs.size(); s++) {
        V ss = subs.at(s);
        SubShader sub;
        sub.tags = read_tags(ss["m_Tags"]);
        sub.lod = int(ss["m_LOD"].i());
        V passes = ss["m_Passes"];
        for (size_t pi = 0; pi < passes.size(); pi++) {
            V p = passes.at(pi);
            ShaderPass pass;
            pass.type = int(p["m_Type"].i());
            pass.use_name = p["m_UseName"].s();
            if (pass.type == 2) pass.grab_name = p["m_TextureName"].s();
            V st = p["m_State"];
            pass.name = st["m_Name"].s();
            pass.tags = read_tags(st["m_Tags"]);
            V b = st["rtBlend0"];
            pass.state.src = state_value(b["srcBlend"]);
            pass.state.dst = state_value(b["destBlend"]);
            pass.state.src_alpha = state_value(b["srcBlendAlpha"]);
            pass.state.dst_alpha = state_value(b["destBlendAlpha"]);
            pass.state.op = state_value(b["blendOp"]);
            pass.state.op_alpha = state_value(b["blendOpAlpha"]);
            pass.state.col_mask = state_value(b["colMask"]);
            pass.state.ztest = state_value(st["zTest"]);
            pass.state.zwrite = state_value(st["zWrite"]);
            pass.state.cull = state_value(st["culling"]);
            pass.state.zclip = state_value(st["zClip"]);
            pass.state.offset_factor = state_value(st["offsetFactor"]);
            pass.state.offset_units = state_value(st["offsetUnits"]);
            auto read_stencil_op = [&](V so) -> StencilOpState {
                StencilOpState out;
                if (!so) return out;
                out.pass = state_value(so["pass"]);
                out.fail = state_value(so["fail"]);
                out.zfail = state_value(so["zFail"]);
                out.comp = state_value(so["comp"]);
                return out;
            };
            pass.state.stencil_op = read_stencil_op(st["stencilOp"]);
            pass.state.stencil_op_front = read_stencil_op(st["stencilOpFront"]);
            pass.state.stencil_op_back = read_stencil_op(st["stencilOpBack"]);
            if (st["stencilRef"]) pass.state.stencil_ref = state_value(st["stencilRef"]);
            if (st["stencilReadMask"]) pass.state.stencil_read_mask = state_value(st["stencilReadMask"]);
            if (st["stencilWriteMask"]) pass.state.stencil_write_mask = state_value(st["stencilWriteMask"]);
            pass.state.has_stencil = pass_has_stencil(pass.state);
            std::map<int, std::string> names;
            V ni = p["m_NameIndices"];
            for (size_t k = 0; k < ni.size(); k++) names[int(ni.at(k)["second"].i())] = ni.at(k)["first"].s();
            if (platform_index >= 0 && pass.type == 0) {
                std::string what = data->name + " pass " + std::to_string(pi);
                const bool straight = pass_uses_straight_alpha(pass.state);
                const bool prepass_final = pass_is_prepass_final(pass.tags);
                read_stage(p["progVertex"], gfx::Stage::Vertex, blob, names, data->name, int(pi), what.c_str(),
                           *data, straight, prepass_final, pass.vs);
                read_stage(p["progFragment"], gfx::Stage::Fragment, blob, names, data->name, int(pi), what.c_str(),
                           *data, straight, prepass_final, pass.ps);
            }
            sub.passes.push_back(std::move(pass));
        }
        data->subshaders.push_back(std::move(sub));
    }
    finalize_shader_queue(*data);
    log_loaded_shader_variants(*data);
    return data;
}

namespace {

// A variant's stage of `program` with `extra` defines, made once and kept with the variant.
const ProgramVariant::CgAlternate& cg_alternate(const ProgramVariant& v, const CgProgram* program,
                                                const std::vector<std::string>& extra = {}) {
    ProgramVariant::CgAlternateKey key{program, extra};
    auto it = v.cg_alternates.find(key);
    if (it != v.cg_alternates.end()) return it->second;
    ProgramVariant::CgAlternate a;
    if (program) {
        a.has_cg = true;
        cg_program_digest(*program, v.key, v.layout, a.cg_sha256, extra);
#ifdef __vita__
        a.program = make_cg_program(device(), *program, v.key, v.layout, extra);
#else
        a.program = v.program;  // the device runs the game's DXBC; only the digest names the Cg program
#endif
    }
    return v.cg_alternates.emplace(std::move(key), std::move(a)).first->second;
}

}  // namespace

PairPrograms pair_programs(const ProgramVariant& vs, const ProgramVariant& ps, bool spot_cookie) {
    ensure_variant_ready(vs);
    ensure_variant_ready(ps);
    PairPrograms out;
    const CgProgram* program = vs.cg;
    if (vs.cg != ps.cg || vs.key.keywords != ps.key.keywords) {  // pick_cg_pair_program, cached per pair
        auto cached = vs.cg_pairs.find(&ps);
        const bool first = cached == vs.cg_pairs.end();
        if (first)
            cached = vs.cg_pairs.emplace(&ps, pick_cg_pair_program(vs.cg, ps.cg, vs.key.shader, vs.key.pass,
                                                                    vs.key.keywords, ps.key.keywords)).first;
        program = cached->second;
        if (first && (program != vs.cg || program != ps.cg)) {
            std::string kw;
            for (const std::string& k : program ? program->keywords : std::vector<std::string>())
                kw += (kw.empty() ? "" : " ") + k;
            RLOG("shader", "%s pass %d: the vertex and fragment variants' keywords differ; both stages run the Cg program "
                 "for their keywords together (%s)", vs.key.shader.c_str(), vs.key.pass,
                 program ? (kw.empty() ? "for any keywords" : kw.c_str()) : "none");
        }
    }
    if (!program && vs.reported_no_cg.insert(&ps).second) {
        // What a game draws that no Cg program covers: on the Vita these draws are dropped, on PC the DXBC draws them.
        // Logged once per (vertex, fragment) variant pair on every target, so a PC run lists what a port's
        // cg-programs.txt still needs, fragment-only keywords included.
        std::string kw;
        for (const std::string& k : vs.key.keywords) kw += (kw.empty() ? "" : " ") + k;
        for (const std::string& k : ps.key.keywords)
            if (std::find(vs.key.keywords.begin(), vs.key.keywords.end(), k) == vs.key.keywords.end())
                kw += (kw.empty() ? "" : " ") + k;
        RLOG("shader", "drawn with no Cg program: %s pass %d (keywords: %s)%s", vs.key.shader.c_str(), vs.key.pass,
             kw.empty() ? "none" : kw.c_str(),
#ifdef __vita__
             ": not drawn"
#else
             ": the Vita draws nothing here"
#endif
        );
    }
    out.cg = program;
    const std::vector<std::string> vs_extra =
        (program && program->cross_stage_light_defines)
            ? forward_add_vs_extra_defines(vs.key, vs.layout, ps.key, ps.layout)
            : std::vector<std::string>{};
    std::vector<std::string> ps_extra;
    if (program && program->has_spot_cookie_variant && spot_cookie) ps_extra.emplace_back("RADICAL_SPOT_COOKIE");

    const ProgramVariant* stages[2] = {&vs, &ps};
    for (int s = 0; s < 2; s++) {
        const ProgramVariant& v = *stages[s];
        const std::vector<std::string>& extra = s == 0 ? vs_extra : ps_extra;
        gfx::Program* prog = v.program.get();
        const uint8_t* digest = v.has_cg ? v.cg_sha256 : nullptr;
        if (v.cg != program || !extra.empty()) {
            const ProgramVariant::CgAlternate& a = cg_alternate(v, program, extra);
            prog = a.program.get();
            digest = a.has_cg ? a.cg_sha256 : nullptr;
        }
        (s == 0 ? out.vs : out.ps) = prog;
        (s == 0 ? out.vs_cg : out.ps_cg) = digest;
    }
#ifndef __vita__
    // RADICAL_GPU_COST: which Vita fragment program this PC pixel shader stands for (its GXP's cache key), so the
    // estimate can weigh its pixels by what that program costs on the Vita.
    if (out.ps && gfx::gpu_cost::enabled() && !gfx::gpu_cost::fragment_known(out.ps)) {
        if (program)
            gfx::gpu_cost::set_fragment_key(
                out.ps, gfx::gxm::cache_key(gfx::Stage::Fragment, program->fragment,
                                            cg_defines(*program, ps.key, ps.layout, ps_extra)));
        else
            gfx::gpu_cost::set_fragment_none(out.ps);
    }
#endif
    return out;
}

gfx::Program* sprite_grid_vertex_program(const ProgramVariant& vs, const ProgramVariant& ps) {
    ensure_variant_ready(vs);
    ensure_variant_ready(ps);
    const CgProgram* program =
        pick_cg_pair_program(vs.cg, ps.cg, vs.key.shader, vs.key.pass, vs.key.keywords, ps.key.keywords);
    if (!program || program->game || !program->sprite_spot_scissor || program->pass != 0) return nullptr;
    static const std::vector<std::string> kGridExtra{"RADICAL_SPRITE_GRID"};
    return cg_alternate(vs, program, kGridExtra).program.get();
}

void expand_lazy_variants(const ShaderData& s, const StageProgram& cp) {
    if (!cp.lazy || !cp.variants.empty()) return;
    auto& p = const_cast<StageProgram&>(cp);
    const StageProgram::LazyTable& tbl = *p.lazy;
    if (!tbl.blob || !tbl.blob->ensure_entries()) {
        p.lazy.reset();
        return;
    }
    if (!tbl.compact_entries.empty()) {
        p.variants.reserve(tbl.compact_entries.size());
        for (const auto& ce : tbl.compact_entries) {
            if (ce.blob_index < 0 || size_t(ce.blob_index) >= tbl.blob->entries.size()) continue;
            ProgramVariant pv;
            pv.gpu_program_type = ce.gpu_program_type;
            pv.keywords.assign(tbl.compact_kws.begin() + ce.kw_offset,
                               tbl.compact_kws.begin() + ce.kw_offset + ce.kw_count);
            auto def = std::make_shared<ProgramVariant::Deferred>();
            def->blob = tbl.blob;
            def->common = tbl.common;
            def->blob_index = ce.blob_index;
            def->inline_params = tbl.inline_params;
            def->param_blob_index = -1;
            def->stage = tbl.stage;
            def->shader = tbl.shader;
            def->pass = tbl.pass;
            def->pass_straight_alpha = tbl.pass_straight_alpha;
            def->pass_is_prepass_final = tbl.pass_is_prepass_final;
            def->keyword_names.reserve(pv.keywords.size());
            for (uint16_t k : pv.keywords)
                if (k < s.keyword_names.size()) def->keyword_names.push_back(s.keyword_names[k]);
            pv.deferred = std::move(def);
            pv.materialized = false;
            p.variants.push_back(std::move(pv));
        }
        if (p.cache) {
            std::lock_guard<platform::Mutex> hold(p.cache->lock);
            p.cache->chosen.clear();
            p.cache->empty_choice.store(-2, std::memory_order_relaxed);
            p.cache->empty_gen.store(~uint64_t(0), std::memory_order_release);
        }
        p.lazy.reset();
        return;
    }
    ser::ByteReader r(tbl.raw_subprogs.data(), tbl.raw_subprogs.size(), tbl.big_endian);
    const int32_t tiers = r.i32();
    if (!r.ok() || tiers < 0) {
        p.lazy.reset();
        return;
    }
    std::set<std::vector<uint16_t>> seen_keywords;
    for (int32_t t = 0; t < tiers; t++) {
        const int32_t count = r.i32();
        if (!r.ok() || count < 0) break;
        for (int32_t i = 0; i < count; i++) {
            const int32_t blob_idx = int32_t(r.u32());
            const int32_t kws = r.i32();
            if (!r.ok() || kws < 0) break;
            std::vector<uint16_t> kw;
            kw.reserve(size_t(kws));
            for (int32_t k = 0; k < kws; k++) kw.push_back(r.u16());
            r.align(4);
            if (tbl.layout.has_shader_requirements) r.skip(8);
            const int gpu_type = (tbl.layout.gpu_type_size == 1) ? int(r.i8()) : int(r.i32());
            if (!r.ok()) break;
            if (tbl.layout.gpu_type_aligned || tbl.layout.elem_aligned) r.align(4);
            if (!is_d3d11_type(gpu_type, tbl.stage)) continue;
            std::sort(kw.begin(), kw.end());
            if (!seen_keywords.insert(kw).second) continue;
            if (blob_idx < 0 || size_t(blob_idx) >= tbl.blob->entries.size()) continue;
            ProgramVariant pv;
            pv.gpu_program_type = gpu_type;
            pv.keywords = std::move(kw);
            auto def = std::make_shared<ProgramVariant::Deferred>();
            def->blob = tbl.blob;
            def->common = tbl.common;
            def->blob_index = blob_idx;
            def->param_blob_index =
                lazy_lookup_param_blob_index(tbl.raw_param_indices, tbl.big_endian, uint32_t(t), uint32_t(i));
            def->stage = tbl.stage;
            def->shader = tbl.shader;
            def->pass = tbl.pass;
            def->pass_straight_alpha = tbl.pass_straight_alpha;
            def->pass_is_prepass_final = tbl.pass_is_prepass_final;
            def->keyword_names.reserve(pv.keywords.size());
            for (uint16_t k : pv.keywords)
                if (k < s.keyword_names.size()) def->keyword_names.push_back(s.keyword_names[k]);
            pv.deferred = std::move(def);
            pv.materialized = false;
            p.variants.push_back(std::move(pv));
        }
        r.align(4);
    }
    if (p.cache) {
        std::lock_guard<platform::Mutex> hold(p.cache->lock);
        p.cache->chosen.clear();
        p.cache->empty_choice.store(-2, std::memory_order_relaxed);
        p.cache->empty_gen.store(~uint64_t(0), std::memory_order_release);
    }
    p.lazy.reset();
}

namespace {

// ensure_variant_ready_impl for a variant selected from `s`: a first materialization after a scene's objects are in is
// a first use the first-use trace records (the shader, pass, stage and the variant's keywords), since it may read the
// shader's program blob from storage.
void ready_variant(const ShaderData& s, const ProgramVariant& v, bool only_if_precompiled) {
    if (v.materialized) return;
    if (!first_use::tracing_variants() || !v.deferred || !s.source) {
        ensure_variant_ready_impl(v, false, only_if_precompiled);
        return;
    }
    const std::shared_ptr<const ProgramVariant::Deferred> def = v.deferred;
    first_use::VariantScope traced(s.source, def->pass, int(def->stage), def->keyword_names);
    ensure_variant_ready_impl(v, false, only_if_precompiled);
    if (v.materialized) traced.done();
}

// Each missing or extra keyword changes one feature. The count of enabled
// keywords is constant across candidates, so minimizing enabled - on + off
// is equivalent to maximizing on - off. Cross-add to avoid unsigned wrap.
// At equal distance retain the most requested features, then prefer the
// default keyword of a multi_compile set and finally serialized order.
bool closer_variant(size_t on, size_t off, size_t rank, size_t best_on, size_t best_off, size_t best_rank) {
    if (on + best_off != best_on + off) return on + best_off > best_on + off;
    if (on != best_on) return on > best_on;
    return rank < best_rank;
}

// `exact` (sorted keyword indices): the variant with exactly those keywords, or none; neither the global keywords nor
// the material choice cache take part (warm_variant).
const ProgramVariant* select_lazy_variant(const ShaderData& s, const StageProgram& p,
                                          const std::vector<std::string>& keywords, bool only_if_precompiled,
                                          const std::vector<uint16_t>* exact = nullptr) {
    const StageProgram::LazyTable& tbl = *p.lazy;
    if (!tbl.has_d3d11) return nullptr;
    VariantCache* cache = exact ? nullptr : p.cache.get();
    const uint64_t generation = global_keywords_generation();
    auto fetch_at = [&](int idx) -> const ProgramVariant* {
        if (idx < 0) return nullptr;
        const ProgramVariant* chosen = nullptr;
        {
            std::lock_guard<platform::Mutex> hold(tbl.lock);
            if (size_t(idx) < tbl.materialized.size()) chosen = &tbl.materialized[size_t(idx)];
        }
        if (!chosen) return nullptr;
        ready_variant(s, *chosen, only_if_precompiled);
        return chosen->materialized ? chosen : nullptr;
    };
    if (keywords.empty() && cache && cache->empty_gen.load(std::memory_order_acquire) == generation) {
        const int idx = cache->empty_choice.load(std::memory_order_relaxed);
        if (idx >= -1) return fetch_at(idx);
    }
    thread_local std::string key;
    key.clear();
    for (const std::string& k : keywords) {
        key += k;
        key += '\n';
    }
    if (cache) {
        std::lock_guard<platform::Mutex> hold(cache->lock);
        if (cache->generation != generation) {
            cache->chosen.clear();
            cache->generation = generation;
            cache->empty_choice.store(-2, std::memory_order_relaxed);
            cache->empty_gen.store(~uint64_t(0), std::memory_order_release);
        }
        auto it = cache->chosen.find(key);
        if (it != cache->chosen.end()) {
            const int chosen_idx = it->second;
            if (keywords.empty()) {
                cache->empty_choice.store(chosen_idx, std::memory_order_relaxed);
                cache->empty_gen.store(generation, std::memory_order_release);
            }
            return fetch_at(chosen_idx);
        }
    }
    const std::vector<std::string>& globals = global_keywords();
    thread_local std::vector<uint8_t> enabled;
    enabled.assign(s.keyword_names.size(), 0);
    for (size_t k = 0; k < s.keyword_names.size() && !exact; k++) {
        const std::string& name = s.keyword_names[k];
        const bool local = k < s.keyword_flags.size() && (s.keyword_flags[k] & 1);
        enabled[k] = std::find(keywords.begin(), keywords.end(), name) != keywords.end() ||
                     (!local && std::find(globals.begin(), globals.end(), name) != globals.end());
    }
    thread_local std::vector<uint16_t> own;
    bool found = false;
    size_t best_on = 0, best_off = 0, best_rank = 0;
    uint32_t best_tier = 0, best_index = 0;
    int32_t best_blob_idx = -1;
    int best_gpu_type = 0;
    size_t best_kw_pos = 0;
    int32_t best_kw_count = 0;

    if (!tbl.compact_entries.empty()) {
        for (size_t idx = 0; idx < tbl.compact_entries.size(); idx++) {
            const auto& ce = tbl.compact_entries[idx];
            size_t on = 0, off = 0, rank = 0;
            const uint16_t* kptr = tbl.compact_kws.data() + ce.kw_offset;
            if (exact) {
                if (found) continue;
                if (ce.kw_count != exact->size()) continue;
                bool eq = true;
                for (uint16_t k = 0; k < ce.kw_count; k++) {
                    if (kptr[k] != (*exact)[k]) {
                        eq = false;
                        break;
                    }
                }
                if (!eq) continue;
            } else {
                for (uint16_t k = 0; k < ce.kw_count; k++) {
                    const uint16_t ki = kptr[k];
                    if (ki < enabled.size() && enabled[ki]) {
                        on++;
                    } else {
                        off++;
                        rank += ki;
                    }
                }
            }
            if (!found || closer_variant(on, off, rank, best_on, best_off, best_rank)) {
                found = true;
                best_on = on;
                best_off = off;
                best_rank = rank;
                best_tier = 0;
                best_index = uint32_t(idx);
                best_blob_idx = ce.blob_index;
                best_gpu_type = ce.gpu_program_type;
                best_kw_pos = ce.kw_offset;
                best_kw_count = ce.kw_count;
            }
        }
    } else {
        ser::ByteReader r(tbl.raw_subprogs.data(), tbl.raw_subprogs.size(), tbl.big_endian);
        const int32_t tiers = r.i32();
        if (r.ok() && tiers > 0) {
            for (int32_t t = 0; t < tiers; t++) {
                const int32_t count = r.i32();
                if (!r.ok() || count < 0) break;
                for (int32_t i = 0; i < count; i++) {
                    const int32_t blob_idx = int32_t(r.u32());
                    const int32_t kws = r.i32();
                    if (!r.ok() || kws < 0) break;
                    const size_t kw_pos = r.pos();
                    size_t on = 0, off = 0, rank = 0;
                    own.clear();
                    for (int32_t k = 0; k < kws; k++) {
                        const uint16_t ki = r.u16();
                        if (exact) own.push_back(ki);
                        if (ki < enabled.size() && enabled[ki]) {
                            on++;
                        } else {
                            off++;
                            rank += ki;
                        }
                    }
                    r.align(4);
                    if (tbl.layout.has_shader_requirements) r.skip(8);
                    const int gpu_type = (tbl.layout.gpu_type_size == 1) ? int(r.i8()) : int(r.i32());
                    if (!r.ok()) break;
                    if (tbl.layout.gpu_type_aligned || tbl.layout.elem_aligned) r.align(4);
                    if (!is_d3d11_type(gpu_type, tbl.stage)) continue;
                    if (exact) {
                        if (found) continue;
                        std::sort(own.begin(), own.end());
                        if (own != *exact) continue;
                    }
                    if (!found || closer_variant(on, off, rank, best_on, best_off, best_rank)) {
                        found = true;
                        best_on = on;
                        best_off = off;
                        best_rank = rank;
                        best_tier = uint32_t(t);
                        best_index = uint32_t(i);
                        best_blob_idx = blob_idx;
                        best_gpu_type = gpu_type;
                        best_kw_pos = kw_pos;
                        best_kw_count = kws;
                    }
                }
                r.align(4);
            }
        }
    }

    int chosen_idx = -1;
    const ProgramVariant* chosen = nullptr;
    if (found && tbl.blob) {
        const uint64_t slot_key = (uint64_t(best_tier) << 32) | uint64_t(best_index);
        std::lock_guard<platform::Mutex> hold(tbl.lock);
        auto it = tbl.by_slot.find(slot_key);
        if (it != tbl.by_slot.end()) {
            chosen_idx = int(it->second);
            chosen = &tbl.materialized[it->second];
        } else {
            ProgramVariant pv;
            pv.gpu_program_type = best_gpu_type;
            pv.keywords.reserve(size_t(best_kw_count));
            if (!tbl.compact_entries.empty()) {
                pv.keywords.assign(tbl.compact_kws.begin() + best_kw_pos,
                                   tbl.compact_kws.begin() + best_kw_pos + best_kw_count);
            } else {
                ser::ByteReader kr(tbl.raw_subprogs.data() + best_kw_pos, size_t(best_kw_count) * 2, tbl.big_endian);
                for (int32_t k = 0; k < best_kw_count; k++) pv.keywords.push_back(kr.u16());
                std::sort(pv.keywords.begin(), pv.keywords.end());
            }
            auto def = std::make_shared<ProgramVariant::Deferred>();
            def->blob = tbl.blob;
            def->common = tbl.common;
            def->blob_index = best_blob_idx;
            def->inline_params = tbl.inline_params;
            def->param_blob_index = tbl.inline_params
                                        ? -1
                                        : lazy_lookup_param_blob_index(tbl.raw_param_indices, tbl.big_endian, best_tier,
                                                                       best_index);
            def->stage = tbl.stage;
            def->shader = tbl.shader;
            def->pass = tbl.pass;
            def->pass_straight_alpha = tbl.pass_straight_alpha;
            def->pass_is_prepass_final = tbl.pass_is_prepass_final;
            def->keyword_names.reserve(pv.keywords.size());
            for (uint16_t k : pv.keywords)
                if (k < s.keyword_names.size()) def->keyword_names.push_back(s.keyword_names[k]);
            pv.deferred = std::move(def);
            pv.materialized = false;
            const size_t new_idx = tbl.materialized.size();
            tbl.materialized.push_back(std::move(pv));
            tbl.by_slot.emplace(slot_key, new_idx);
            chosen_idx = int(new_idx);
            chosen = &tbl.materialized[new_idx];
        }
    }
    if (cache) {
        std::lock_guard<platform::Mutex> hold(cache->lock);
        if (cache->generation == generation) {
            cache->chosen[key] = chosen_idx;
            if (keywords.empty()) {
                cache->empty_choice.store(chosen_idx, std::memory_order_relaxed);
                cache->empty_gen.store(generation, std::memory_order_release);
            }
        }
    }
    if (!chosen) return nullptr;
    ready_variant(s, *chosen, only_if_precompiled);
    return chosen->materialized ? chosen : nullptr;
}

const ProgramVariant* select_variant_impl(const ShaderData& s, const StageProgram& p,
                                          const std::vector<std::string>& keywords, bool only_if_precompiled) {
    if (p.variants.empty()) {
        if (p.lazy) return select_lazy_variant(s, p, keywords, only_if_precompiled);
        return nullptr;
    }
    if (p.variants.size() == 1) {
        ready_variant(s, p.variants[0], only_if_precompiled);
        return p.variants[0].materialized ? &p.variants[0] : nullptr;
    }
    // The cache: one choice per set of material keywords, cleared when the global keywords change.
    VariantCache* cache = p.cache.get();
    const uint64_t generation = global_keywords_generation();
    if (keywords.empty() && cache && cache->empty_gen.load(std::memory_order_acquire) == generation) {
        const int idx = cache->empty_choice.load(std::memory_order_relaxed);
        if (idx >= -1) {
            if (idx < 0) return nullptr;
            const ProgramVariant& chosen = p.variants[size_t(idx)];
            ready_variant(s, chosen, only_if_precompiled);
            return chosen.materialized ? &chosen : nullptr;
        }
    }
    thread_local std::string key;
    key.clear();
    for (const std::string& k : keywords) {
        key += k;
        key += '\n';
    }
    if (cache) {
        std::lock_guard<platform::Mutex> hold(cache->lock);
        if (cache->generation != generation) {
            cache->chosen.clear();
            cache->generation = generation;
            cache->empty_choice.store(-2, std::memory_order_relaxed);
            cache->empty_gen.store(~uint64_t(0), std::memory_order_release);
        }
        auto it = cache->chosen.find(key);
        if (it != cache->chosen.end()) {
            const int chosen_idx = it->second;
            if (keywords.empty()) {
                cache->empty_choice.store(chosen_idx, std::memory_order_relaxed);
                cache->empty_gen.store(generation, std::memory_order_release);
            }
            if (chosen_idx < 0) return nullptr;
            const ProgramVariant& chosen = p.variants[size_t(chosen_idx)];
            ready_variant(s, chosen, only_if_precompiled);
            return chosen.materialized ? &chosen : nullptr;
        }
    }
    const std::vector<std::string>& globals = global_keywords();
    // Which of the shader's keywords are enabled, worked out once per call (variants are scored many times over).
    thread_local std::vector<uint8_t> enabled;
    enabled.assign(s.keyword_names.size(), 0);
    for (size_t k = 0; k < s.keyword_names.size(); k++) {
        const std::string& name = s.keyword_names[k];
        // A local keyword is enabled by the material alone; a global one by either.
        const bool local = k < s.keyword_flags.size() && (s.keyword_flags[k] & 1);
        enabled[k] = std::find(keywords.begin(), keywords.end(), name) != keywords.end() ||
                     (!local && std::find(globals.begin(), globals.end(), name) != globals.end());
    }
    const ProgramVariant* best = nullptr;
    size_t best_on = 0, best_off = 0, best_rank = 0;
    for (const ProgramVariant& v : p.variants) {
        size_t on = 0, off = 0, rank = 0;
        for (uint16_t k : v.keywords) {
            if (k < enabled.size() && enabled[k]) {
                on++;
            } else {
                off++;
                rank += k;
            }
        }
        if (!best || closer_variant(on, off, rank, best_on, best_off, best_rank)) {
            best = &v;
            best_on = on;
            best_off = off;
            best_rank = rank;
        }
    }
    if (cache) {
        std::lock_guard<platform::Mutex> hold(cache->lock);
        if (cache->generation == generation) {
            const int chosen_idx = best ? int(best - p.variants.data()) : -1;
            cache->chosen[key] = chosen_idx;
            if (keywords.empty()) {
                cache->empty_choice.store(chosen_idx, std::memory_order_relaxed);
                cache->empty_gen.store(generation, std::memory_order_release);
            }
        }
    }
    if (!best) return nullptr;
    ready_variant(s, *best, only_if_precompiled);
    return best->materialized ? best : nullptr;
}

}  // namespace

// Score the enabled material and global keywords against the available variants.
// A multi_compile set can require a default keyword no material explicitly enables.
const ProgramVariant* select_variant(const ShaderData& s, const StageProgram& p, const std::vector<std::string>& keywords) {
    return select_variant_impl(s, p, keywords, /*only_if_precompiled=*/false);
}

const ProgramVariant* select_exact_variant(const ShaderData& s, const StageProgram& p,
                                          const std::vector<std::string>& keywords, bool only_if_precompiled) {
    std::vector<uint16_t> want;
    for (const std::string& k : keywords) {
        auto it = std::find(s.keyword_names.begin(), s.keyword_names.end(), k);
        if (it == s.keyword_names.end()) return nullptr;  // a keyword the shader doesn't have
        want.push_back(uint16_t(it - s.keyword_names.begin()));
    }
    std::sort(want.begin(), want.end());
    want.erase(std::unique(want.begin(), want.end()), want.end());
    if (p.variants.empty()) return p.lazy ? select_lazy_variant(s, p, keywords, only_if_precompiled, &want) : nullptr;
    for (const ProgramVariant& c : p.variants) {
        std::vector<uint16_t> own(c.keywords.begin(), c.keywords.end());
        std::sort(own.begin(), own.end());
        if (own != want) continue;
        ready_variant(s, c, only_if_precompiled);
        return c.materialized ? &c : nullptr;
    }
    return nullptr;
}

namespace {
std::vector<std::shared_ptr<const ShaderBlob>> g_variant_warm_blobs;  // segments warm_variant keeps for its shader
}  // namespace

bool warm_variant(const ShaderData& s, int pass, gfx::Stage stage, const std::vector<std::string>& keywords) {
    if (!render::device()) return false;
    const SubShader* sub = s.active();
    if (!sub || pass < 0 || size_t(pass) >= sub->passes.size()) return false;
    const ShaderPass& sp = sub->passes[size_t(pass)];
    if (sp.type != 0) return false;
    const StageProgram& prog = stage == gfx::Stage::Vertex ? sp.vs : sp.ps;
    // Keep the decompressed segment for the next variant of this shader (warmup_scene_shaders' way).
    const bool keep_was = g_warmup_keep_blob_cache;
    auto* const blobs_was = g_warmup_blobs;
    g_warmup_keep_blob_cache = true;
    g_warmup_blobs = &g_variant_warm_blobs;
#ifdef __vita__
    const bool only_if_precompiled = true;  // never a run-time compile ahead of the draw
#else
    const bool only_if_precompiled = false;
#endif
    g_warm_no_cg_too = true;
    const ProgramVariant* v = select_exact_variant(s, prog, keywords, only_if_precompiled);
    g_warm_no_cg_too = false;
    g_warmup_keep_blob_cache = keep_was;
    g_warmup_blobs = blobs_was;
    return v != nullptr;
}

void release_variant_warm_cache() {
    for (const auto& b : g_variant_warm_blobs)
        if (b) b->release_cache();
    g_variant_warm_blobs.clear();
    release_frame_shader_cache();
}

void release_frame_shader_cache() { frame_segment_cache().clear(); }

FrameShaderCacheStats frame_shader_cache_stats_for_test() {
    auto& c = frame_segment_cache();
    std::lock_guard<platform::Mutex> lk(c.mu);
    return {c.hits, c.misses, c.evictions, c.slots.size(), c.total_bytes, c.prefix_fallbacks};
}

void reset_frame_shader_cache_stats_for_test() {
    auto& c = frame_segment_cache();
    std::lock_guard<platform::Mutex> lk(c.mu);
    c.hits = 0;
    c.misses = 0;
    c.evictions = 0;
    c.prefix_fallbacks = 0;
}

void set_frame_shader_cache_limits_for_test(size_t max_bytes, size_t max_entries) {
    auto& c = frame_segment_cache();
    std::lock_guard<platform::Mutex> lk(c.mu);
    c.slots.clear();
    c.total_bytes = 0;
    c.budget_bytes = max_bytes;
    c.max_entries = max_entries;
}

void set_frame_shader_cache_c_heap_probe_for_test(int64_t (*probe)(), size_t min_free_bytes) {
    auto& c = frame_segment_cache();
    std::lock_guard<platform::Mutex> lk(c.mu);
    c.c_heap_probe = probe;
    c.min_free_c_heap = probe ? min_free_bytes : FrameSegmentCache::kDefaultMinFreeCHeapBytes;
}

namespace {

template <class MapOrSet>
void add_tree_container_nodes(const MapOrSet& c, HeapBytes& h) {
    // Red-black tree node: 3 pointers (parent/left/right) + color word + value_type.
    h.add_repeated(c.size(), 3 * sizeof(void*) + sizeof(size_t) + sizeof(typename MapOrSet::value_type));
}

void add_string_map_bytes(const std::map<std::string, std::string>& m, HeapBytes& h) {
    add_tree_container_nodes(m, h);
    for (const auto& kv : m) {
        h.add(string_heap_bytes(kv.first));
        h.add(string_heap_bytes(kv.second));
    }
}

void add_cb_layouts_bytes(const std::vector<CBLayout>& cbs, HeapBytes& h) {
    h.add(vector_heap_bytes(cbs));
    for (const CBLayout& cb : cbs) {
        h.add(string_heap_bytes(cb.name));
        h.add(vector_heap_bytes(cb.params));
        for (const CBParam& cp : cb.params) h.add(string_heap_bytes(cp.name));
    }
}

void add_tex_bindings_bytes(const std::vector<TexBinding>& texs, HeapBytes& h) {
    h.add(vector_heap_bytes(texs));
    for (const TexBinding& tb : texs) h.add(string_heap_bytes(tb.name));
}

void add_shader_blob_bytes(const std::shared_ptr<const ShaderBlob>& blob,
                           std::unordered_set<const void*>& seen_shared, HeapBytes& h) {
    if (!blob || !seen_shared.insert(blob.get()).second) return;
    h.add(sizeof(ShaderBlob));
    h.add(vector_heap_bytes(blob->compressed));
    for (const auto& cs : blob->compressed) h.add(vector_heap_bytes(cs.data));
    h.add(vector_heap_bytes(blob->entries));
    h.add(vector_heap_bytes(blob->cached_data));
}

void add_stage_common_bytes(const std::shared_ptr<const StageCommonParams>& common,
                            std::unordered_set<const void*>& seen_shared, HeapBytes& h) {
    if (!common || !seen_shared.insert(common.get()).second) return;
    h.add(sizeof(StageCommonParams));
    add_cb_layouts_bytes(common->cbs, h);
    h.add(vector_heap_bytes(common->cb_bindings));
    for (const auto& b : common->cb_bindings) h.add(string_heap_bytes(b.first));
    add_tex_bindings_bytes(common->textures, h);
    h.add(vector_heap_bytes(common->samplers));
}

void add_program_variant_fields(const ProgramVariant& v, std::unordered_set<const void*>& seen_shared, HeapBytes& h) {
    h.add(vector_heap_bytes(v.keywords));
    add_cb_layouts_bytes(v.cbs, h);
    add_tex_bindings_bytes(v.textures, h);
    h.add(vector_heap_bytes(v.samplers));
    h.add(string_heap_bytes(v.key.shader));
    h.add(vector_heap_bytes(v.key.keywords));
    for (const std::string& kw : v.key.keywords) h.add(string_heap_bytes(kw));
    h.add(vector_heap_bytes(v.layout.constants));
    for (const auto& c : v.layout.constants) h.add(string_heap_bytes(c.name));
    h.add(vector_heap_bytes(v.layout.textures));
    for (const auto& t : v.layout.textures) h.add(string_heap_bytes(t.name));
    add_tree_container_nodes(v.cg_alternates, h);
    for (const auto& kv : v.cg_alternates) {
        h.add(vector_heap_bytes(kv.first.second));
        for (const std::string& s : kv.first.second) h.add(string_heap_bytes(s));
    }
    add_tree_container_nodes(v.cg_pairs, h);
    add_tree_container_nodes(v.reported_no_cg, h);
    if (v.deferred && seen_shared.insert(v.deferred.get()).second) {
        const auto& def = *v.deferred;
        h.add(sizeof(ProgramVariant::Deferred));
        h.add(string_heap_bytes(def.shader));
        h.add(vector_heap_bytes(def.keyword_names));
        for (const std::string& kw : def.keyword_names) h.add(string_heap_bytes(kw));
        add_shader_blob_bytes(def.blob, seen_shared, h);
        add_stage_common_bytes(def.common, seen_shared, h);
    }
}

void add_stage_program_bytes(const StageProgram& sp, std::unordered_set<const void*>& seen_shared, HeapBytes& h) {
    h.add(vector_heap_bytes(sp.variants));
    for (const ProgramVariant& v : sp.variants) add_program_variant_fields(v, seen_shared, h);
    if (sp.cache && seen_shared.insert(sp.cache.get()).second) {
        h.add(sizeof(VariantCache));
        std::lock_guard<platform::Mutex> lk(sp.cache->lock);
        h.add(unordered_heap_bytes(sp.cache->chosen));
        for (const auto& kv : sp.cache->chosen) h.add(string_heap_bytes(kv.first));
    }
    if (sp.lazy && seen_shared.insert(sp.lazy.get()).second) {
        const StageProgram::LazyTable& lt = *sp.lazy;
        h.add(sizeof(StageProgram::LazyTable));
        h.add(vector_heap_bytes(lt.raw_subprogs));
        h.add(vector_heap_bytes(lt.raw_param_indices));
        h.add(vector_heap_bytes(lt.compact_entries));
        h.add(vector_heap_bytes(lt.compact_kws));
        h.add(string_heap_bytes(lt.shader));
        add_shader_blob_bytes(lt.blob, seen_shared, h);
        add_stage_common_bytes(lt.common, seen_shared, h);
        std::lock_guard<platform::Mutex> lk(lt.lock);
        if (!lt.materialized.empty()) {
            h.add(lt.materialized.size() * sizeof(ProgramVariant));
            for (const ProgramVariant& v : lt.materialized) add_program_variant_fields(v, seen_shared, h);
        }
        h.add(unordered_heap_bytes(lt.by_slot));
    }
}

}  // namespace

void add_shader_data_memory(const ShaderData* sd, std::unordered_set<const void*>& seen_shared, HeapBytes& out) {
    if (!sd || !seen_shared.insert(sd).second) return;
    out.add(sizeof(ShaderData));
    out.add(string_heap_bytes(sd->name));
    out.add(string_heap_bytes(sd->fallback));
    out.add(vector_heap_bytes(sd->properties));
    for (const ShaderProperty& p : sd->properties) {
        out.add(string_heap_bytes(p.name));
        out.add(string_heap_bytes(p.default_texture));
    }
    out.add(vector_heap_bytes(sd->property_index));
    out.add(vector_heap_bytes(sd->keyword_names));
    for (const std::string& kw : sd->keyword_names) out.add(string_heap_bytes(kw));
    out.add(vector_heap_bytes(sd->keyword_flags));
    out.add(vector_heap_bytes(sd->subshaders));
    for (const SubShader& sub : sd->subshaders) {
        add_string_map_bytes(sub.tags, out);
        out.add(vector_heap_bytes(sub.passes));
        for (const ShaderPass& pass : sub.passes) {
            out.add(string_heap_bytes(pass.name));
            out.add(string_heap_bytes(pass.use_name));
            out.add(string_heap_bytes(pass.grab_name));
            add_string_map_bytes(pass.tags, out);
            add_stage_program_bytes(pass.vs, seen_shared, out);
            add_stage_program_bytes(pass.ps, seen_shared, out);
        }
    }
}

HeapBytes frame_shader_cache_memory() {
    auto& c = frame_segment_cache();
    std::lock_guard<platform::Mutex> lk(c.mu);
    HeapBytes h;
    h.add(vector_heap_bytes(c.slots));
    for (const auto& slot : c.slots) {
        if (slot.data) {
            h.add(sizeof(std::vector<uint8_t>));
            h.add(vector_heap_bytes(*slot.data));
        }
    }
    return h;
}

}  // namespace radical::render
