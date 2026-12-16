#pragma once

#include <algorithm>
#include <vector>

namespace radical::physics3d {

// PhysX reuses released slots on later steps. Retire a batch in component creation
// order so unrelated object IDs cannot change the solver order through hash buckets.
// Keep the usual no-removal path allocation-free.
template<class Map, class Remove>
void remove_missing(Map& entries, Remove remove) {
    std::vector<typename Map::iterator> missing;
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        if (!it->second.seen) missing.push_back(it);
        else it->second.seen = false;
    }
    std::sort(missing.begin(), missing.end(), [](auto a, auto b) { return a->first < b->first; });
    for (auto it : missing) {
        remove(it->second);
        entries.erase(it);
    }
}

}  // namespace radical::physics3d
