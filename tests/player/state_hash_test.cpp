// Unit tests of the per-frame state checksum's engine-free part (player/state_hash_core.h): the hash depends on the
// entries' identities and values only, never on the order they were collected in; every value bit and every identity
// changes it; the line formats tools/state_diff.py parses stay as documented (docs/run-harness.md, "State hash").
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "player/state_hash_core.h"
#include "test_runner.h"

using namespace radical::player::state_hash;

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

std::vector<Entry> sample() {
    std::vector<Entry> v;
    Entry g;
    g.kind = Kind::Globals;
    g.add(42);
    g.add_double(1.5);
    g.add_double(1.48);
    for (uint32_t w : {1u, 2u, 3u, 4u}) g.add(w);
    v.push_back(g);
    for (int i = 0; i < 50; i++) {
        Entry e;
        e.kind = Kind::GameObject;
        e.id = (i % 2 ? -1 : 1) * (1000 + i * 7);  // scene ids are positive, runtime ones negative
        for (int k = 0; k < 10; k++) e.add_float(float(i) * 0.25f + float(k));
        v.push_back(e);
    }
    for (int i = 0; i < 5; i++) {
        Entry e;
        e.kind = Kind::Rigidbody2D;
        e.id = 2000 + i;
        for (int k = 0; k < 6; k++) e.add_float(float(k) - float(i));
        v.push_back(e);
        for (int layer = 0; layer < 2; layer++) {
            Entry a;
            a.kind = Kind::Animator;
            a.id = 3000 + i;
            a.sub = layer;
            a.add(uint32_t(-12345 + layer));
            a.add_float(0.5f * float(layer + i));
            v.push_back(a);
        }
    }
    return v;
}

}  // namespace

RADICAL_TEST_MAIN() {
    std::vector<Entry> base = sample();
    sort_entries(base);
    const uint64_t h0 = hash_entries(base);

    // The collection order never matters: shuffled copies sort back to the same hash.
    std::mt19937 rng(1234);
    for (int round = 0; round < 20; round++) {
        std::vector<Entry> v = sample();
        std::shuffle(v.begin(), v.end(), rng);
        sort_entries(v);
        expect(hash_entries(v) == h0, "shuffled collection order gives the same hash (round " + std::to_string(round) + ")");
    }
    // Sorted by kind, then id, then sub.
    bool ordered = true;
    for (size_t i = 1; i < base.size(); i++) {
        const Entry &a = base[i - 1], &b = base[i];
        if (a.kind > b.kind || (a.kind == b.kind && (a.id > b.id || (a.id == b.id && a.sub >= b.sub)))) ordered = false;
    }
    expect(ordered, "entries sort by (kind, id, sub)");
    expect(base.front().kind == Kind::Globals, "globals first");

    // One flipped bit anywhere changes the hash: a float's lowest bit, the id, the layer, a removed entry.
    {
        std::vector<Entry> v = base;
        v[10].words[3] ^= 1u;
        expect(hash_entries(v) != h0, "a float's lowest bit changes the hash");
    }
    {
        std::vector<Entry> v = base;
        v[10].id += 1;
        expect(hash_entries(v) != h0, "an id changes the hash");
    }
    {
        std::vector<Entry> v = base;
        v.back().sub += 1;
        expect(hash_entries(v) != h0, "an animator layer changes the hash");
    }
    {
        std::vector<Entry> v = base;
        v.pop_back();
        expect(hash_entries(v) != h0, "a missing entry changes the hash");
    }
    {
        // Values swapped between two objects: same multiset of words, different state.
        std::vector<Entry> v = base;
        std::swap(v[5].words, v[6].words);
        expect(hash_entries(v) != h0, "values moved to another object change the hash");
    }
    {
        // -0.0 and 0.0 are different bits: exact float bits, as the docs promise.
        Entry a, b;
        a.kind = b.kind = Kind::GameObject;
        a.add_float(0.0f);
        b.add_float(-0.0f);
        expect(hash_entries({a}) != hash_entries({b}), "-0.0 and 0.0 hash differently");
    }
    expect(hash_entries({}) == hash_entries({}), "the empty state hashes the same twice");

    // KeyBy::Path: the ids don't count, the paths do; entries sharing a path are told apart by their values, so the
    // hash doesn't depend on which of them was collected first.
    {
        auto keyed = [](std::vector<Entry> v, int32_t id_shift) {
            for (Entry& e : v) {
                if (e.kind == Kind::Globals) continue;
                e.path = uint32_t(e.id % 7) * 2654435761u;  // several entries share each path
                e.id += id_shift;
            }
            return v;
        };
        std::vector<Entry> a = keyed(sample(), 0), b = keyed(sample(), -100000);
        std::mt19937 r2(99);
        std::shuffle(b.begin(), b.end(), r2);
        sort_entries(a, KeyBy::Path);
        sort_entries(b, KeyBy::Path);
        const uint64_t ha = hash_entries(a, KeyBy::Path);
        expect(hash_entries(b, KeyBy::Path) == ha, "path keying: other ids and collection order give the same hash");
        expect(hash_entries(a, KeyBy::Id) != hash_entries(b, KeyBy::Id), "id keying sees the other ids");
        std::vector<Entry> c = a;
        c[12].path ^= 1u;
        sort_entries(c, KeyBy::Path);
        expect(hash_entries(c, KeyBy::Path) != ha, "path keying: a path changes the hash");
        std::vector<Entry> d = a;
        d[12].words[0] ^= 1u;
        sort_entries(d, KeyBy::Path);
        expect(hash_entries(d, KeyBy::Path) != ha, "path keying: a value changes the hash");
    }

    // Line formats.
    expect(state_line(7, -1, 0x0123456789abcdefull, 12) == "STATE f=7 h=0123456789abcdef n=12", "STATE line");
    expect(state_line(7, 2, 0xffull, 3) == "FIXED f=7 s=2 h=00000000000000ff n=3", "FIXED line");
    {
        Entry e;
        e.kind = Kind::Rigidbody2D;
        e.id = -5;
        for (float f : {1.0f, 2.5f, 0.1f, -3.0f, 0.0f, 90.0f}) e.add_float(f);
        const std::string d = detail_line(3, -1, e, "Root/Player Body");
        expect(d == "DETAIL f=3 s=- rb2d id=-5 sub=0 x=1 y=2.5 angle=0.100000001 vx=-3 vy=0 av=90 path=Root/Player Body",
               "DETAIL line: " + d);
    }
    {
        Entry e;
        e.kind = Kind::Globals;
        e.add(9);
        e.add_double(0.25);
        e.add_double(0.2);
        for (uint32_t w : {0xau, 0xbu, 0xcu, 0xdu}) e.add(w);
        const std::string d = detail_line(9, 1, e, "");
        expect(d == "DETAIL f=9 s=1 globals id=0 sub=0 frame_count=9 time=0.25 fixed_time=0.20000000000000001 "
                    "rng0=0000000a rng1=0000000b rng2=0000000c rng3=0000000d path=",
               "DETAIL globals line: " + d);
    }

    std::printf("state_hash: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
