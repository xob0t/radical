// The engine-free part of the per-frame state checksum (player/state_hash.h): what one object contributes, the
// order entries are hashed in, the hash itself, and the line formats. Kept apart from the engine so a unit test can
// check that the hash doesn't depend on the order entries were collected in.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::player::state_hash {

enum class Kind : uint8_t {
    Globals = 0,      // Time.frameCount, time, fixedTime, UnityEngine.Random's state
    GameObject = 1,   // world position, rotation and lossy scale of an active GameObject
    Rigidbody2D = 2,  // position, angle, velocity and angular velocity
    Animator = 3,     // per layer: the current state's full path hash and normalized time
};

const char* kind_name(Kind k);

// One contribution: up to kMaxWords 32-bit words (float bits, ints), keyed by a stable identity.
struct Entry {
    static constexpr size_t kMaxWords = 10;
    int32_t id = 0;   // the object's instance id (Globals: 0)
    uint32_t path = 0;  // a hash of its GameObject's path from the root (KeyBy::Path; Globals: 0)
    Kind kind = Kind::Globals;
    uint8_t count = 0;
    int32_t sub = 0;  // tells entries of one object apart (an Animator's layer)
    uint32_t words[kMaxWords] = {};

    void add(uint32_t w) {
        if (count < kMaxWords) words[count++] = w;
    }
    void add_float(float f);
    void add_double(double d);  // two words, low then high
};

// What identifies an entry. Id: the object's instance id. Path: its GameObject's path from the root
// (RADICAL_STATE_HASH_KEY=path), so two runs whose objects were created in another order, or that loaded objects
// that never become active in one of them, hash the same when the same objects sit in the same places with the
// same values; entries with the same path are told apart by their values.
enum class KeyBy : uint8_t { Id, Path };

// Sorts the entries by (kind, id, sub), or with KeyBy::Path by (kind, path, sub, values): the hash never depends on
// the order they were collected in (a class table's slot order, pointers), only on their identities and values.
void sort_entries(std::vector<Entry>& entries, KeyBy key = KeyBy::Id);
// 64-bit hash of sorted entries: identity (the id, or with KeyBy::Path the path hash) and every word, so two runs
// differ exactly when a value or the set of objects does.
uint64_t hash_entries(const std::vector<Entry>& entries, KeyBy key = KeyBy::Id);

// `STATE f=<frame> h=<16 hex digits> n=<entries>`, or, after a FixedUpdate step,
// `FIXED f=<frame> s=<step> h=<16 hex digits> n=<entries>` (step from 0 within the frame). No newline.
std::string state_line(int frame, int step, uint64_t hash, size_t count);
// `DETAIL f=<frame> s=<step|-> <kind> id=<id> sub=<sub> <field>=<value> ... path=<path>`: the path goes last, since
// GameObject names may hold spaces. Values print with %.9g (a float's exact value) or as integers. No newline.
std::string detail_line(int frame, int step, const Entry& e, const std::string& path);

}  // namespace radical::player::state_hash
