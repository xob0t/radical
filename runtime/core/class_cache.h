// ClassCache: a cached, generation-checked list of the live objects of one class (core/object.h's objects_of_class).
#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/object.h"

namespace radical {

// Generation-keyed cache over objects_of_class<T>(id), returning an immutable shared_ptr snapshot.
// Rebuilds only when class_generation(id) changes (an object of that class is made, destroyed, or retired).
// Callers keep the returned shared_ptr alive across their loop so re-entrant creation/destruction cannot
// invalidate the vector being iterated.
template <class T>
class ClassCache {
public:
    using Snapshot = std::shared_ptr<const std::vector<T*>>;

    explicit ClassCache(ClassID id) : id_(id) {}

    Snapshot get(bool* rebuilt = nullptr) { return get_impl(nullptr, nullptr, rebuilt); }

    template <class Compare>
    Snapshot get(Compare&& less, bool* rebuilt = nullptr) {
        return get_impl(nullptr, &less, rebuilt);
    }

    // Zero-refcount read-only view for tight main-thread queries that neither invoke managed callbacks nor
    // create/destroy objects while iterating.
    const std::vector<T*>& view(bool* rebuilt = nullptr) { return *view_impl(nullptr, nullptr, rebuilt); }

    template <class Compare>
    const std::vector<T*>& view(Compare&& less, bool* rebuilt = nullptr) {
        return *view_impl(nullptr, &less, rebuilt);
    }

    template <class Keep, class Compare>
    Snapshot get_filtered(Keep&& keep, Compare&& less, bool* rebuilt = nullptr) {
        return get_impl(&keep, &less, rebuilt);
    }

    uint64_t generation() const { return generation_; }

private:
    template <class KeepPtr, class ComparePtr>
    const Snapshot& view_impl(KeepPtr keep, ComparePtr less, bool* rebuilt) {
        const uint64_t gen = class_generation(id_);
        if (list_ && gen == generation_) {
            if (rebuilt) *rebuilt = false;
            return list_;
        }
        std::vector<T*> out = objects_of_class<T>(id_);
        if constexpr (!std::is_same_v<KeepPtr, std::nullptr_t>) {
            out.erase(std::remove_if(out.begin(), out.end(), [&](const T* o) { return !(*keep)(o); }), out.end());
        }
        if constexpr (!std::is_same_v<ComparePtr, std::nullptr_t>) {
            std::sort(out.begin(), out.end(), *less);
        }
        generation_ = gen;
        list_ = std::make_shared<const std::vector<T*>>(std::move(out));
        if (rebuilt) *rebuilt = true;
        return list_;
    }

    template <class KeepPtr, class ComparePtr>
    Snapshot get_impl(KeepPtr keep, ComparePtr less, bool* rebuilt) {
        return view_impl(keep, less, rebuilt);
    }

    ClassID id_;
    uint64_t generation_ = ~uint64_t(0);
    Snapshot list_;
};

}  // namespace radical
