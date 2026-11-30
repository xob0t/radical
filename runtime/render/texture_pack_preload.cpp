// Reading a texture pack's pages ahead (texture_pack_preload.h).
#include "render/texture_pack_preload.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <new>

#include "core/sha256.h"

namespace radical::render::texture_pack {

namespace {

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

void expand_rgba4444(const uint8_t* in, size_t texels, uint8_t* out) {
    for (size_t t = 0; t < texels; t++) {
        const uint16_t v = uint16_t(in[2 * t] | (in[2 * t + 1] << 8));
        for (int c = 0; c < 4; c++) out[4 * t + size_t(c)] = uint8_t(((v >> (4 * c)) & 15) * 17);
    }
}

Preloader::Preloader(const PackFolder& folder, size_t cap) : folder_(folder), cap_(cap) {}

Preloader::~Preloader() { stop(); }

bool Preloader::start() {
    if (thread_.joinable()) return true;
    try {
        thread_ = std::thread([this] { run(); });
    } catch (...) {
        return false;
    }
    return true;
}

void Preloader::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
        c_.cancelled += queue_.size();
        queue_.clear();
        if (working_ >= 0) drop_working_ = true;
    }
    work_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lk(mu_);
    while (!ready_.empty()) drop(ready_.begin());
    done_cv_.notify_all();
}

void Preloader::drop(std::unordered_map<int, Ready>::iterator it) {
    c_.wasted++;
    c_.wasted_bytes += it->second.cost;
    c_.held -= it->second.cost;
    ready_.erase(it);
}

bool Preloader::room_for(size_t need, uint64_t serial) {
    while (c_.held + need > cap_) {
        auto oldest = ready_.end();
        for (auto it = ready_.begin(); it != ready_.end(); ++it)
            if (it->second.serial < serial && (oldest == ready_.end() || it->second.order < oldest->second.order)) oldest = it;
        if (oldest == ready_.end()) return false;
        c_.replaced++;
        drop(oldest);
    }
    return true;
}

bool Preloader::enqueue(const PreloadJob& job) {
    if (size_t(job.bytes) > cap_ || job.page < 0) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_ || !thread_.joinable()) return false;
        if (ready_.count(job.page) || working_ == job.page) return false;
        for (const PreloadJob& q : queue_)
            if (q.page == job.page) return false;
        // Behind its own trigger's and newer ones, ahead of older ones.
        auto at = std::find_if(queue_.begin(), queue_.end(), [&](const PreloadJob& q) { return q.serial < job.serial; });
        queue_.insert(at, job);
        c_.queued++;
    }
    work_cv_.notify_one();
    return true;
}

bool Preloader::pending(int page) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (ready_.count(page) || working_ == page) return true;
    for (const PreloadJob& q : queue_)
        if (q.page == page) return true;
    return false;
}

bool Preloader::idle() const {
    std::lock_guard<std::mutex> lk(mu_);
    return queue_.empty() && working_ < 0;
}

std::vector<int> Preloader::pending_pages() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<int> out;
    out.reserve(ready_.size() + queue_.size() + 1);
    for (const auto& r : ready_) out.push_back(r.first);
    if (working_ >= 0) out.push_back(working_);
    for (const PreloadJob& q : queue_) out.push_back(q.page);
    return out;
}

Preloader::Take Preloader::take(int page, std::vector<uint8_t>& out, double* waited_seconds) {
    if (waited_seconds) *waited_seconds = 0;
    std::unique_lock<std::mutex> lk(mu_);
    auto hand_out = [&](std::unordered_map<int, Ready>::iterator it) {
        out = std::move(it->second.texels);
        c_.held -= it->second.cost;
        c_.taken++;
        ready_.erase(it);
        work_cv_.notify_one();  // room for the next one
    };
    auto it = ready_.find(page);
    if (it != ready_.end()) {
        hand_out(it);
        return Take::Prepared;
    }
    if (working_ == page) {
        // Being read now: what is left of it takes no longer than reading it again here would.
        const double t0 = now_seconds();
        done_cv_.wait(lk, [&] { return working_ != page; });
        const double dt = now_seconds() - t0;
        c_.wait_seconds += dt;
        if (waited_seconds) *waited_seconds = dt;
        it = ready_.find(page);
        if (it == ready_.end()) return Take::Absent;  // its read failed: the caller reads it and sees why
        c_.waited++;
        hand_out(it);
        return Take::Waited;
    }
    for (auto q = queue_.begin(); q != queue_.end(); ++q)
        if (q->page == page) {
            // Needed now: the main thread reads it, while the worker goes on with the others.
            queue_.erase(q);
            c_.taken_over++;
            break;
        }
    return Take::Absent;
}

void Preloader::cancel_all(int keep) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto q = queue_.begin(); q != queue_.end();) {
            if (q->page == keep) {
                ++q;
                continue;
            }
            c_.cancelled++;
            q = queue_.erase(q);
        }
        for (auto it = ready_.begin(); it != ready_.end();) {
            auto next = std::next(it);
            if (it->first != keep) drop(it);
            it = next;
        }
        if (working_ >= 0 && working_ != keep) drop_working_ = true;
    }
    work_cv_.notify_all();
}

void Preloader::tick(uint64_t frame, uint64_t stale_after) {
    bool dropped = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        frame_ = frame;
        for (auto it = ready_.begin(); it != ready_.end();) {
            auto next = std::next(it);
            if (it->second.frame + stale_after < frame) {
                drop(it);
                dropped = true;
            }
            it = next;
        }
    }
    if (dropped) work_cv_.notify_all();
}

Preloader::Counters Preloader::counters() const {
    std::lock_guard<std::mutex> lk(mu_);
    return c_;
}

void Preloader::set_test_delay_ms(int ms) {
    std::lock_guard<std::mutex> lk(mu_);
    test_delay_ms_ = ms;
}

void Preloader::run() {
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
        // The next page, once there is room for it under the cap (older triggers' pages making room).
        work_cv_.wait(lk, [&] { return stop_ || (!queue_.empty() && room_for(queue_.front().bytes, queue_.front().serial)); });
        if (stop_) return;
        const PreloadJob job = std::move(queue_.front());
        queue_.pop_front();
        working_ = job.page;
        drop_working_ = false;
        const size_t cost = job.bytes;
        c_.held += cost;
        c_.peak_held = std::max(c_.peak_held, c_.held);
        const int delay = test_delay_ms_;
        lk.unlock();

        if (delay > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        const double t0 = now_seconds();
        std::vector<uint8_t> data, texels;
        std::string why;
        bool ok = false;
        try {
            // A regular file right in the pack's folder, of the manifest's size, checked on the
            // handle it is read from (texture_pack_file.h), then its SHA-256 against the manifest.
            if (folder_.read(job.file, job.bytes, true, data, why) == ReadResult::Ok) {
                uint8_t digest[32];
                sha256(data.data(), data.size(), digest);
                if (std::memcmp(digest, job.sha256, 32) == 0) {
                    if (job.expand_rgba4444) {
                        texels.resize(size_t(job.bytes) * 2);
                        expand_rgba4444(data.data(), job.bytes / 2, texels.data());
                    } else {
                        texels.swap(data);
                    }
                    ok = true;
                }
            }
        } catch (const std::bad_alloc&) {
            ok = false;
        }
        data.clear();
        data.shrink_to_fit();
        const double dt = now_seconds() - t0;

        lk.lock();
        c_.worker_seconds += dt;
        working_ = -1;
        if (!ok) {
            c_.failed++;
            c_.held -= cost;
        } else if (drop_working_ || stop_) {
            c_.wasted++;
            c_.wasted_bytes += cost;
            c_.held -= cost;
        } else {
            ready_[job.page] = Ready{std::move(texels), cost, job.serial, frame_, ++made_};
            c_.prepared++;
        }
        drop_working_ = false;
        done_cv_.notify_all();
    }
}

}  // namespace radical::render::texture_pack
