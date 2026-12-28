#include "player/state_hash_core.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>

namespace radical::player::state_hash {

namespace {

// How each kind's words print in a DETAIL line: a name per value, 'f' a float word, 'd' a double (two words), 'i' an
// int word, 'u' an unsigned word in hex.
struct Field {
    const char* name;
    char type;
};
constexpr Field kGlobals[] = {{"frame_count", 'i'}, {"time", 'd'}, {"fixed_time", 'd'}, {"rng0", 'u'},
                              {"rng1", 'u'},        {"rng2", 'u'}, {"rng3", 'u'}};
constexpr Field kGameObject[] = {{"px", 'f'}, {"py", 'f'}, {"pz", 'f'}, {"rx", 'f'}, {"ry", 'f'},
                                 {"rz", 'f'}, {"rw", 'f'}, {"sx", 'f'}, {"sy", 'f'}, {"sz", 'f'}};
constexpr Field kRigidbody2D[] = {{"x", 'f'}, {"y", 'f'}, {"angle", 'f'}, {"vx", 'f'}, {"vy", 'f'}, {"av", 'f'}};
constexpr Field kAnimator[] = {{"state", 'i'}, {"t", 'f'}};

template <size_t N>
constexpr size_t count_of(const Field (&)[N]) {
    return N;
}

void fields_of(Kind k, const Field*& f, size_t& n) {
    switch (k) {
    case Kind::Globals: f = kGlobals, n = count_of(kGlobals); return;
    case Kind::GameObject: f = kGameObject, n = count_of(kGameObject); return;
    case Kind::Rigidbody2D: f = kRigidbody2D, n = count_of(kRigidbody2D); return;
    case Kind::Animator: f = kAnimator, n = count_of(kAnimator); return;
    }
    f = nullptr, n = 0;
}

inline uint64_t mix(uint64_t h, uint64_t v) {
    // One round of a multiply-xorshift mix per word: cheap, and every input bit reaches the whole state.
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 31;
    return h;
}

}  // namespace

const char* kind_name(Kind k) {
    switch (k) {
    case Kind::Globals: return "globals";
    case Kind::GameObject: return "go";
    case Kind::Rigidbody2D: return "rb2d";
    case Kind::Animator: return "anim";
    }
    return "?";
}

void Entry::add_float(float f) {
    uint32_t w;
    std::memcpy(&w, &f, 4);
    add(w);
}

void Entry::add_double(double d) {
    uint64_t w;
    std::memcpy(&w, &d, 8);
    add(uint32_t(w));
    add(uint32_t(w >> 32));
}

void sort_entries(std::vector<Entry>& entries, KeyBy key) {
    if (key == KeyBy::Path) {
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
            if (a.kind != b.kind) return a.kind < b.kind;
            if (a.path != b.path) return a.path < b.path;
            if (a.sub != b.sub) return a.sub < b.sub;
            if (a.count != b.count) return a.count < b.count;
            return std::lexicographical_compare(a.words, a.words + a.count, b.words, b.words + b.count);
        });
        return;
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.kind != b.kind) return a.kind < b.kind;
        if (a.id != b.id) return a.id < b.id;
        return a.sub < b.sub;
    });
}

uint64_t hash_entries(const std::vector<Entry>& entries, KeyBy key) {
    uint64_t h = 0x52414449434c5354ull;
    for (const Entry& e : entries) {
        const uint32_t ident = key == KeyBy::Path ? e.path : uint32_t(e.id);
        h = mix(h, (uint64_t(uint8_t(e.kind)) << 56) ^ (uint64_t(e.count) << 48) ^ uint64_t(ident));
        h = mix(h, uint64_t(uint32_t(e.sub)));
        for (uint8_t i = 0; i < e.count; i++) h = mix(h, e.words[i]);
    }
    h = mix(h, entries.size());
    return h;
}

std::string state_line(int frame, int step, uint64_t hash, size_t count) {
    char buf[96];
    if (step < 0)
        std::snprintf(buf, sizeof buf, "STATE f=%d h=%016" PRIx64 " n=%" PRIu64, frame, hash, uint64_t(count));
    else
        std::snprintf(buf, sizeof buf, "FIXED f=%d s=%d h=%016" PRIx64 " n=%" PRIu64, frame, step, hash, uint64_t(count));
    return buf;
}

std::string detail_line(int frame, int step, const Entry& e, const std::string& path) {
    std::string out;
    char buf[64];
    if (step < 0)
        std::snprintf(buf, sizeof buf, "DETAIL f=%d s=- %s id=%d sub=%d", frame, kind_name(e.kind), e.id, e.sub);
    else
        std::snprintf(buf, sizeof buf, "DETAIL f=%d s=%d %s id=%d sub=%d", frame, step, kind_name(e.kind), e.id, e.sub);
    out = buf;
    const Field* f = nullptr;
    size_t nf = 0;
    fields_of(e.kind, f, nf);
    size_t w = 0;
    for (size_t i = 0; i < nf && w < e.count; i++) {
        switch (f[i].type) {
        case 'f': {
            float v;
            std::memcpy(&v, &e.words[w++], 4);
            std::snprintf(buf, sizeof buf, " %s=%.9g", f[i].name, double(v));
            break;
        }
        case 'd': {
            if (w + 1 >= e.count) {
                w = e.count;
                continue;
            }
            const uint64_t bits = uint64_t(e.words[w]) | (uint64_t(e.words[w + 1]) << 32);
            w += 2;
            double v;
            std::memcpy(&v, &bits, 8);
            std::snprintf(buf, sizeof buf, " %s=%.17g", f[i].name, v);
            break;
        }
        case 'i': std::snprintf(buf, sizeof buf, " %s=%d", f[i].name, int32_t(e.words[w++])); break;
        default: std::snprintf(buf, sizeof buf, " %s=%08x", f[i].name, e.words[w++]); break;
        }
        out += buf;
    }
    out += " path=";
    out += path;
    return out;
}

}  // namespace radical::player::state_hash
