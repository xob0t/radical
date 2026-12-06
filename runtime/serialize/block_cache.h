// The serialized files' small reads (objects, their headers, inline blobs), through one LRU of 4 KiB blocks that
// every file shares.
//
// Loading a large prefab reads tens of thousands of small objects in the order its references go, which hops
// between the regions of the file that hold each class (GameObjects, RectTransforms, MonoBehaviours, ...). One
// read-ahead window per file refilled 256 KiB for almost every object: Rubinite's start-up read 9.4 GiB that way
// for 30 MiB of objects, which a PC's file cache hides and a Vita's memory card takes most of 20 minutes over.
// Blocks keep each miss small, and a miss right after the previous run of the same file reads ahead, doubling up
// to 256 KiB, so a sequential scan still takes few reads. The budget is fixed, whatever the number of files.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "serialize/io.h"

namespace radical::serialize {

class BlockCache {
public:
    static constexpr size_t kBlock = 4096;
    static constexpr uint32_t kMaxRun = 64;  // read-ahead: at most 64 blocks (256 KiB) per read

    // One file's read-ahead state; the cache's lock guards it.
    struct ReadAhead {
        uint64_t next = UINT64_MAX;  // the block after the last run read
        uint32_t run = 0;            // that run's length
    };
    struct Stats {
        uint64_t hits = 0, misses = 0;  // blocks found, and runs read
        uint64_t bytes = 0;             // read from the files
        size_t blocks = 0, capacity = 0;
    };

    explicit BlockCache(size_t blocks);

    // Reads [offset, offset + len) of `file` (`total` bytes long; its blocks are keyed by `owner`), taking the
    // blocks it has and reading the rest. `io` is held around each read of `file`.
    bool read(uint64_t owner, IFile& file, uint64_t total, uint64_t offset, void* dst, size_t len, ReadAhead& ra,
              std::mutex& io);
    // Drops owner's blocks (its file is closing).
    void forget(uint64_t owner);
    Stats stats() const;
    // For the memory breakdown: owner's blocks, the arena's bytes (0 until first use), how many owners hold blocks.
    size_t blocks_of(uint64_t owner) const;
    size_t arena_bytes() const;
    size_t owners() const;

    // The process's cache, 4 MiB.
    static BlockCache& shared();
    // An owner key no other file has had.
    static uint64_t new_owner();

private:
    struct Key {
        uint64_t owner, block;
        bool operator==(const Key& o) const { return owner == o.owner && block == o.block; }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const { return size_t(k.owner * 0x9E3779B97F4A7C15ull ^ k.block); }
    };
    struct Slot {
        Key key{};
        uint32_t len = 0;
        int prev = -1, next = -1;  // LRU list, most recent at head_
        bool used = false;
    };

    void unlink(int i);
    void push_front(int i);
    void insert_locked(const Key& k, const uint8_t* data, uint32_t len);

    const size_t capacity_;
    mutable std::mutex m_;
    std::vector<uint8_t> arena_;  // capacity_ blocks, made on first use
    std::vector<Slot> slots_;
    std::unordered_map<Key, int, KeyHash> map_;
    int head_ = -1, tail_ = -1;
    size_t used_ = 0;
    std::vector<int> free_;
    Stats stats_;
};

}  // namespace radical::serialize
