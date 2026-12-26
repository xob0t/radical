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
    std::vector<uint8_t> bytes;
    // Program serials identify immutable copy plans. Only camera uploads
    // allocate source keys, one per distinct contributing constant slot.
    struct Source { uint32_t slot; uint64_t key; };
    uint64_t camera_program = 0;
    std::vector<Source> sources;
    uint64_t epoch = 0;
    const void* address = nullptr;

    bool assign(const void* data, size_t size) {
        if (bytes.size() == size && !std::memcmp(bytes.data(), data, size)) return false;
        camera_program = 0;
        last_copies.clear();
        bytes.resize(size);
        std::memcpy(bytes.data(), data, size);
        address = nullptr;
        return true;
    }

    template<class Constants>
    void camera(uint64_t program, size_t size, const std::vector<CameraCopy>& copies, const Constants& constants) {
        if (camera_program == program) {
            bool unchanged = true;
            for (auto& source : sources) {
                const uint64_t key = constants[source.slot].cache_key;
                if (source.key == key) continue;
                source.key = key;
                unchanged = false;
            }
            if (unchanged) return;
        } else {
            // Another program may source the same destination spans from different slots.
            if (!camera_program || bytes.size() != size ||
                !std::equal(last_copies.begin(), last_copies.end(), copies.begin(), copies.end(),
                            [](const CameraCopy& a, const CameraCopy& b) { return a.same_destination(b); })) {
                bytes.assign(size, 0);
                last_copies = copies;
                address = nullptr;
            }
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
