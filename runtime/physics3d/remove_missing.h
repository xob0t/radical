#pragma once

#include <algorithm>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "physics3d/scene.h"

namespace radical::physics3d {

// PhysX reuses released slots on later steps. Record lifecycle order by creation
// serial (objects can be freed before the next sync), then release missing entries
// and replaced joints in that order. No allocation on the usual no-removal path.
class RemovalBatch {
public:
    bool empty() const { return order_.empty() && pending_.empty(); }

    // A later destroy can report the same actor again before sync. Keep its first exit.
    void disabled(uint32_t serial) { order_.try_emplace(serial, order_.size()); }

    // A joint disabled and re-enabled in the same step still gets a fresh constraint.
    // Keep the old release in its original lifecycle position, even on an unchanged actor.
    void replace_disabled_joint(uint32_t serial, JointId& id) {
        if (id == no_joint || order_.empty()) return;
        if (auto pos = order_.find(serial); pos != order_.end()) {
            pending_.emplace_back(pos->second, id);
            id = no_joint;
        }
    }

    template<class Table>
    bool collect_one_table(Table& table, uint32_t serial) {
        const size_t idx = table.find_index(serial);
        if (idx == Table::npos) return false;
        const auto pos = order_.find(serial);
        const uint64_t order = pos == order_.end() ? (uint64_t{1} << 32) + serial : pos->second;
        pending_.push_back({order, table.at(idx).id});
        table.erase_at(idx);
        return true;
    }

    template<class Table>
    void collect_table(Table& table) {
        for (size_t i = table.size(); i-- > 0;) {
            auto& entry = table.at(i);
            if (entry.seen) {
                entry.seen = false;
                continue;
            }
            const uint32_t serial = table.serial_at(i);
            const auto pos = order_.find(serial);
            const uint64_t order = pos == order_.end() ? (uint64_t{1} << 32) + serial : pos->second;
            pending_.push_back({order, entry.id});
            table.erase_at(i);
        }
    }

    template<class Map>
    bool collect_one(Map& entries, uint32_t serial) {
        auto it = entries.find(serial);
        if (it == entries.end()) return false;
        const auto pos = order_.find(serial);
        const uint64_t order = pos == order_.end() ? (uint64_t{1} << 32) + serial : pos->second;
        pending_.push_back({order, it->second.id});
        if constexpr (std::is_same_v<decltype(it->second.id), ControllerId>)
            pending_.back().body = it->second.query_body;
        entries.erase(it);
        return true;
    }

    template<class Map>
    void collect(Map& entries) {
        for (auto it = entries.begin(); it != entries.end();) {
            auto& entry = it->second;
            if (entry.seen) {
                entry.seen = false;
                ++it;
                continue;
            }
            const auto pos = order_.find(it->first);
            // Changes without a lifecycle notification retain a stable creation-order fallback.
            const uint64_t order = pos == order_.end() ? (uint64_t{1} << 32) + it->first : pos->second;
            pending_.push_back({order, entry.id});
            if constexpr (std::is_same_v<decltype(entry.id), ControllerId>)
                pending_.back().body = entry.query_body;
            it = entries.erase(it);
        }
    }

    void flush(Scene& scene) {
        if (pending_.empty() && order_.empty()) return;
        // Release pending joints before actors so removing a shared body never
        // retires attached joints in hash order, even across SetActive(false) or
        // separate destroys in the same step.
        std::sort(pending_.begin(), pending_.end(), [](const Item& a, const Item& b) {
            const bool aj = a.joint != no_joint, bj = b.joint != no_joint;
            return aj != bj ? aj : a.order < b.order;
        });
        for (const auto& r : pending_) {
            if (r.body) scene.remove(r.body);
            if (r.controller != no_controller) scene.remove_controller(r.controller);
            if (r.joint != no_joint) scene.remove_joint(r.joint);
        }
        pending_.clear();
        if (!order_.empty()) order_.clear();
    }

private:
    struct Item {
        uint64_t order;
        BodyId body = no_body;
        ControllerId controller = no_controller;
        JointId joint = no_joint;

        Item(uint64_t order, BodyId body) : order(order), body(body) {}
        Item(uint64_t order, ControllerId controller) : order(order), controller(controller) {}
        Item(uint64_t order, JointId joint) : order(order), joint(joint) {}
    };
    std::unordered_map<uint32_t, uint32_t> order_;
    std::vector<Item> pending_;
};

}  // namespace radical::physics3d
