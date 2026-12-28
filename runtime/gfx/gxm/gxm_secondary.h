// Portable GXP secondary-buffer reflection and staging. Unlike the default buffer,
// a BUFFER[n] has an explicit byte size and its own address, independent of the
// currently patched program and of default-uniform reservation.
#pragma once

#include <algorithm>
#include <cstring>
#include "gfx/device.h"

namespace radical::gfx::gxm {

constexpr uint32_t kSecondarySlots = 14;

inline bool add_secondary_buffer(Program& program, uint32_t slot, uint32_t bytes, const char* name) {
    if (slot >= kSecondarySlots || !bytes || bytes > 65536 || program.uniform_buffer(slot)) return false;
    program.uniform_buffers.push_back({slot, bytes, name ? name : "", {}});
    return true;
}

inline bool add_secondary_member(Program& program, uint32_t slot, const char* name, uint32_t word,
                                 uint32_t components, uint32_t elements, bool f32) {
    for (auto& b : program.uniform_buffers) {
        if (b.slot != slot) continue;
        if (!name || word >= (b.bytes + 3) / 4 || !components || !elements) return false;
        // psp2cgc emits anonymous category-4 buffers, with qualified names on
        // the category-1 parameters. Resource indices of members count words.
        if (b.name.empty()) b.name = std::string(name).substr(0, std::strcspn(name, ".["));
        b.members.push_back({name, word * 4, components, elements, f32});
        return true;
    }
    return false;
}

struct CameraCopy {
    uint32_t slot, src, dst, bytes;
    bool same_destination(const CameraCopy& o) const { return dst == o.dst && bytes == o.bytes; }
    bool operator==(const CameraCopy& o) const {
        return slot == o.slot && src == o.src && dst == o.dst && bytes == o.bytes;
    }
};

// Resolve the struct once. Use the same Unity constant bytes as the default path,
// including light selection, matrix orientation, and property overrides.
inline std::vector<CameraCopy> camera_copies(const UniformBufferLayout& b, const ProgramLayout& layout) {
    std::vector<CameraCopy> out;
    if (b.slot != 1 || b.name != "u_PerCamera") return out;
    for (const auto& m : b.members) {
        if (!m.f32 || !m.components || m.components > 4 || (m.elements > 1 && m.components != 4) ||
            m.offset >= b.bytes || m.elements > (b.bytes - m.offset) / (4 * m.components)) continue;
        const auto dot = m.name.find('.');
        if (dot == std::string::npos) continue;
        const auto field = m.name.substr(dot + 1);
        for (const auto& c : layout.constants) {
            if (c.name != field || c.slot < 0 || c.slot >= 16 || c.offset < 0 || c.bytes <= 0) continue;
            out.push_back({uint32_t(c.slot), uint32_t(c.offset), m.offset,
                           std::min(uint32_t(c.bytes), 4 * m.components * m.elements)});
            break;
        }
    }
    return out;
}

// Shadow in cached CPU memory. Comparing individual fields avoids reassembling a
// camera block when the same source CB also contains a different object matrix.
struct SecondaryUpload {
    // Threshold above which explicit per-draw bindings (e.g. skinned bone palettes) stream
    // directly from caller memory into the transient ring instead of shadow-copying into `bytes`.
    static constexpr size_t kDirectStreamThreshold = 256;
    static constexpr uint8_t kMaxVerifiedProgs = 4;
    static constexpr uint8_t kMaxInlineSources = 4;

    std::vector<uint8_t> bytes;
    // Program serials identify immutable copy plans. Only camera uploads
    // track source keys (up to kMaxInlineSources distinct contributing constant slots inline;
    // plans touching > kMaxInlineSources distinct slots set overflowed=true and fall back
    // to exact byte-comparison without early return).
    struct Source { uint32_t slot; uint64_t key; };
    struct SourceList {
        Source items[kMaxInlineSources]{};
        uint8_t count = 0;
        bool overflowed = false;
        size_t size() const { return count; }
        bool empty() const { return count == 0 && !overflowed; }
        void clear() { count = 0; overflowed = false; }
        void push_back(const Source& s) {
            if (count < kMaxInlineSources) items[count++] = s;
            else overflowed = true;
        }
        Source& operator[](size_t i) { return items[i]; }
        const Source& operator[](size_t i) const { return items[i]; }
        Source* begin() { return items; }
        Source* end() { return items + count; }
        const Source* begin() const { return items; }
        const Source* end() const { return items + count; }
    };
    uint64_t camera_program = 0;
    SourceList sources;
    // Program serials already proven to have the exact same (slot, src, dst, bytes) copy list
    // as `last_copies`, allowing cross-shader switches to skip std::equal + source rebuild + memcmp.
    uint64_t verified_progs[kMaxVerifiedProgs]{};
    uint8_t verified_count = 0;
    uint8_t verified_next = 0;
    uint64_t epoch = 0;
    const void* address = nullptr;
    const void* direct_data = nullptr;
    size_t direct_size = 0;

    const void* payload_data() const { return direct_data ? direct_data : bytes.data(); }
    size_t payload_size() const { return direct_data ? direct_size : bytes.size(); }

    bool assign(const void* data, size_t size) {
        if (!direct_data && bytes.size() == size && !std::memcmp(bytes.data(), data, size)) return false;
        direct_data = nullptr;
        direct_size = 0;
        camera_program = 0;
        sources.clear();
        verified_count = 0;
        verified_next = 0;
        last_copies.clear();
        bytes.resize(size);
        std::memcpy(bytes.data(), data, size);
        address = nullptr;
        return true;
    }

    void assign_direct(const void* data, size_t size) {
        direct_data = data;
        direct_size = size;
        camera_program = 0;
        sources.clear();
        verified_count = 0;
        verified_next = 0;
        last_copies.clear();
        bytes.clear();
        address = nullptr;
    }

    bool same_payload(const SecondaryUpload& other) const {
        const size_t sz = payload_size();
        if (sz != other.payload_size()) return false;
        if (!sz) return true;
        return payload_data() == other.payload_data() || !std::memcmp(payload_data(), other.payload_data(), sz);
    }

    bool is_verified_program(uint64_t program) const {
        for (uint8_t i = 0; i < verified_count; ++i)
            if (verified_progs[i] == program) return true;
        return false;
    }

    void note_verified_program(uint64_t program) {
        if (is_verified_program(program)) return;
        verified_progs[verified_next] = program;
        verified_next = uint8_t((verified_next + 1u) % kMaxVerifiedProgs);
        if (verified_count < kMaxVerifiedProgs) ++verified_count;
    }

    template<class Constants>
    void camera(uint64_t program, size_t size, const std::vector<CameraCopy>& copies, const Constants& constants) {
        if (direct_data) {
            direct_data = nullptr;
            direct_size = 0;
            address = nullptr;
        }
        bool same_plan = (camera_program == program);
        if (!same_plan && camera_program && bytes.size() == size && is_verified_program(program)) {
            camera_program = program;
            same_plan = true;
        }
        if (same_plan) {
            if (!sources.overflowed) {
                bool unchanged = true;
                for (auto& source : sources) {
                    const uint64_t key = constants[source.slot].cache_key;
                    if (source.key == key) continue;
                    source.key = key;
                    unchanged = false;
                }
                if (unchanged) return;
            }
        } else {
            // Check whether this program has the exact same copy plan (same slots, offsets, sizes).
            if (camera_program && bytes.size() == size && last_copies == copies) {
                note_verified_program(program);
                camera_program = program;
                if (!sources.overflowed) {
                    bool unchanged = true;
                    for (auto& source : sources) {
                        const uint64_t key = constants[source.slot].cache_key;
                        if (source.key == key) continue;
                        source.key = key;
                        unchanged = false;
                    }
                    if (unchanged) return;
                }
            } else {
                // Another program may source the same destination spans from different slots.
                if (!camera_program || bytes.size() != size ||
                    !std::equal(last_copies.begin(), last_copies.end(), copies.begin(), copies.end(),
                                [](const CameraCopy& a, const CameraCopy& b) { return a.same_destination(b); })) {
                    bytes.assign(size, 0);
                    address = nullptr;
                }
                last_copies = copies;
                verified_count = 0;
                verified_next = 0;
                note_verified_program(program);
                camera_program = program;
                sources.clear();
                uint32_t seen = 0;
                for (const auto& copy : copies) {
                    const uint32_t bit = 1u << copy.slot;
                    if (seen & bit) continue;
                    seen |= bit;
                    sources.push_back({copy.slot, constants[copy.slot].cache_key});
                }
            }
        }
        for (const auto& copy : copies) {
            const auto& cb = constants[copy.slot];
            auto* dst = bytes.data() + copy.dst;
            if (cb.size() >= size_t(copy.src) + copy.bytes) {
                const auto* src = cb.data() + copy.src;
                if (!std::memcmp(src, dst, copy.bytes)) continue;
                std::memcpy(dst, src, copy.bytes);
            } else {
                if (std::all_of(dst, dst + copy.bytes, [](uint8_t v) { return !v; })) continue;
                std::memset(dst, 0, copy.bytes);
            }
            address = nullptr;
        }
    }

    bool current(uint64_t ring_epoch) const { return address && epoch == ring_epoch; }
    std::vector<CameraCopy> last_copies;
};

// Ensures [address, address + declared_bytes) lies inside [ring_base, ring_base + ring_size).
inline bool secondary_span_fits(const void* address, const uint8_t* ring_base, size_t ring_size,
                                size_t declared_bytes) {
    if (!address || !ring_base) return false;
    const auto* p = static_cast<const uint8_t*>(address);
    if (p < ring_base) return false;
    const size_t off = size_t(p - ring_base);
    return off <= ring_size && declared_bytes <= ring_size - off;
}

// Reserves transient ring bytes so every newly uploaded secondary buffer (and on wrap, every active
// buffer of the draw) keeps its full reflected byte size inside the mapped transient ring.
// Includes 48 bytes for 64-byte alignment from a 16-byte-aligned ring allocation.
inline size_t secondary_transient_request(size_t head, size_t ring_size, size_t need, size_t need_span,
                                          size_t all, size_t all_span) {
    if (!need) return 0;
    const size_t cur_req = std::max(need, need_span);
    if (head <= ring_size && cur_req + 48 <= ring_size - head) return need + 48;
    return std::max(all, all_span) + 48;
}

}  // namespace radical::gfx::gxm
