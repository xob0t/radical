// Messages logged on threads other than the main one, waiting for the main thread to hand them to
// Application.logMessageReceivedThreaded (scripting/managed.cpp). Only the main thread reads or calls the game's log
// handlers: a worker never touches the managed handler fields that the main thread subscribes and unsubscribes.
// Bounded: past `capacity` waiting messages, new ones are dropped and counted.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "core/mutex.h"

namespace radical::managed {

class WorkerLogQueue {
public:
    struct Message {
        std::string condition, stack_trace;
        int32_t log_type = 0;
    };

    explicit WorkerLogQueue(size_t capacity = 1024) : capacity_(capacity) {}

    // Any thread. False when the queue is full (the message is dropped and counted).
    bool push(Message m) {
        std::lock_guard<platform::Mutex> lock(mutex_);
        if (queue_.size() >= capacity_) {
            dropped_++;
            return false;
        }
        queue_.push_back(std::move(m));
        return true;
    }

    // The main thread: every waiting message, in the order pushed (each thread's in its own order), and the number
    // dropped since the last take.
    uint64_t take(std::vector<Message>& out) {
        out.clear();
        std::lock_guard<platform::Mutex> lock(mutex_);
        out.swap(queue_);
        const uint64_t d = dropped_;
        dropped_ = 0;
        return d;
    }

private:
    platform::Mutex mutex_;
    std::vector<Message> queue_;
    size_t capacity_;
    uint64_t dropped_ = 0;
};

}  // namespace radical::managed
