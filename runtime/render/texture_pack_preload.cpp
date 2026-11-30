// Reading a texture pack's pages ahead (texture_pack_preload.h).
#include "render/texture_pack_preload.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <new>
#include <thread>

#include "core/sha256.h"

namespace radical::render::texture_pack {

namespace {

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void release(std::vector<uint8_t>& v) { std::vector<uint8_t>().swap(v); }

}  // namespace

void expand_rgba4444(const uint8_t* in, size_t texels, uint8_t* out) {
    for (size_t t = 0; t < texels; t++) {
        const uint16_t v = uint16_t(in[2 * t] | (in[2 * t + 1] << 8));
        for (int c = 0; c < 4; c++) out[4 * t + size_t(c)] = uint8_t(((v >> (4 * c)) & 15) * 17);
    }
}

void expand_rgba4444_in_place(uint8_t* buf, size_t texels) {
    // Texel t is read from bytes 2t and 2t+1 before bytes 4t to 4t+3 are written. Going down from
    // the last texel, every byte written is at or past 4t >= 2t + 2 (t >= 1), where the texels still
    // to be read (below t) no longer are; texel 0 is read before it is written.
    for (size_t t = texels; t-- > 0;) {
        const uint16_t v = uint16_t(buf[2 * t] | (buf[2 * t + 1] << 8));
        for (int c = 0; c < 4; c++) buf[4 * t + size_t(c)] = uint8_t(((v >> (4 * c)) & 15) * 17);
    }
}

// --- Prepared --------------------------------------------------------------------------------

Prepared::Prepared(Prepared&& o) noexcept : owner_(o.owner_), buf_(std::move(o.buf_)), charge_(o.charge_) {
    o.owner_ = nullptr;
    o.charge_ = 0;
}

Prepared& Prepared::operator=(Prepared&& o) noexcept {
    if (this != &o) {
        reset();
        owner_ = o.owner_;
        buf_ = std::move(o.buf_);
        charge_ = o.charge_;
        o.owner_ = nullptr;
        o.charge_ = 0;
    }
    return *this;
}

void Prepared::reset() {
    if (!owner_) return;
    Preloader* owner = owner_;
    owner_ = nullptr;
    owner->returned(std::move(buf_), charge_);
    release(buf_);
    charge_ = 0;
}

// --- Preloader -------------------------------------------------------------------------------

Preloader::Preloader(const PackFolder& folder, std::vector<PreloadPage> pages, size_t cap) : folder_(folder), cap_(cap) {
    slots_.resize(pages.size());
    for (size_t i = 0; i < pages.size(); i++) slots_[i].page = std::move(pages[i]);
    queue_.reserve(slots_.size());
    ready_.reserve(slots_.size());
    pool_.reserve(kPoolBuffers);
}

Preloader::~Preloader() { stop(); }

bool Preloader::start() {
    std::lock_guard<std::mutex> lk(mu_);
    if (started_) return true;
    if (stop_) return false;
    // The worker waits for this lock before it looks at anything.
    started_ = thread_.start("radical_tp_preload", [this] { run(); }, platform::NativeThread::kDefaultStack);
    return started_;
}

void Preloader::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
        c_.cancelled += queue_.size();
        for (int q : queue_) slots_[size_t(q)].state = State::Idle;
        queue_.clear();
        if (working_ >= 0) drop_working_ = true;
    }
    work_cv_.notify_all();
    thread_.join();
    std::lock_guard<std::mutex> lk(mu_);
    while (!ready_.empty()) drop(ready_.back());
    free_pool();
    done_cv_.notify_all();
}

void Preloader::remove_ready(int page) {
    auto it = std::find(ready_.begin(), ready_.end(), page);
    if (it != ready_.end()) ready_.erase(it);
}

void Preloader::drop(int page) {
    Slot& s = slots_[size_t(page)];
    c_.wasted++;
    c_.wasted_bytes += s.cost;
    c_.held -= s.cost;
    s.cost = 0;
    release(s.texels);
    s.state = State::Idle;
    remove_ready(page);
}

void Preloader::give_back(std::vector<uint8_t>&& buf, size_t charge) {
    c_.held -= charge;
    const size_t capacity = buf.capacity();
    if (!stop_ && capacity > 0 && pool_.size() < kPoolBuffers && c_.held + capacity <= cap_) {
        pool_.push_back(Pooled{std::move(buf), frame_});  // within the capacity reserved: no allocation
        c_.held += capacity;
        c_.pooled += capacity;
    } else {
        release(buf);
    }
}

void Preloader::free_pool() {
    for (Pooled& p : pool_) {
        c_.held -= p.buf.capacity();
        c_.pooled -= p.buf.capacity();
    }
    pool_.clear();
}

void Preloader::returned(std::vector<uint8_t>&& buf, size_t charge) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        c_.leased -= charge;
        give_back(std::move(buf), charge);
    }
    work_cv_.notify_one();  // room for the next one
}

bool Preloader::room_for(size_t need, uint64_t serial, std::vector<uint8_t>& reuse, bool& reused) {
    // A pooled buffer of about that size: the smallest that holds it, and not more than twice it,
    // so a big buffer isn't charged for a small page.
    size_t best = pool_.size();
    for (size_t k = 0; k < pool_.size(); k++) {
        const size_t c = pool_[k].buf.capacity();
        if (c >= need && c <= 2 * need && (best == pool_.size() || c < pool_[best].buf.capacity())) best = k;
    }
    if (best < pool_.size()) {
        reuse = std::move(pool_[best].buf);
        c_.pooled -= reuse.capacity();
        pool_.erase(pool_.begin() + std::ptrdiff_t(best));
        reused = true;
        c_.pool_reuses++;
        return true;
    }
    while (c_.held + need > cap_) {
        if (!pool_.empty()) {
            c_.held -= pool_.back().buf.capacity();
            c_.pooled -= pool_.back().buf.capacity();
            pool_.pop_back();
            continue;
        }
        int oldest = -1;
        for (int r : ready_) {
            const Slot& s = slots_[size_t(r)];
            if (r != claimed_ && s.serial < serial && (oldest < 0 || s.order < slots_[size_t(oldest)].order)) oldest = r;
        }
        if (oldest < 0) return false;
        c_.replaced++;
        drop(oldest);
    }
    reused = false;
    return true;
}

bool Preloader::enqueue(int page, uint64_t serial) {
    if (page < 0 || size_t(page) >= slots_.size()) return false;
    Slot& s = slots_[size_t(page)];
    if (s.page.texel_bytes() > cap_ || s.page.bytes == 0) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_ || !started_ || s.state != State::Idle) return false;
        // Behind its own trigger's and newer ones, ahead of older ones. Each page is in the queue at
        // most once, so it never outgrows the capacity reserved for every page.
        auto at = std::find_if(queue_.begin(), queue_.end(), [&](int q) { return slots_[size_t(q)].serial < serial; });
        queue_.insert(at, page);
        s.state = State::Queued;
        s.serial = serial;
        c_.queued++;
    }
    work_cv_.notify_one();
    return true;
}

bool Preloader::pending(int page) const {
    if (page < 0 || size_t(page) >= slots_.size()) return false;
    std::lock_guard<std::mutex> lk(mu_);
    return slots_[size_t(page)].state != State::Idle;
}

bool Preloader::idle() const {
    std::lock_guard<std::mutex> lk(mu_);
    return queue_.empty() && working_ < 0;
}

bool Preloader::has_work() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !queue_.empty() || working_ >= 0 || !ready_.empty() || !pool_.empty();
}

void Preloader::pending_pages(std::vector<int>& out) const {
    out.clear();
    std::lock_guard<std::mutex> lk(mu_);
    out.insert(out.end(), ready_.begin(), ready_.end());
    if (working_ >= 0) out.push_back(working_);
    out.insert(out.end(), queue_.begin(), queue_.end());
}

Preloader::Take Preloader::take(int page, Prepared& out, double* waited_seconds) {
    if (waited_seconds) *waited_seconds = 0;
    out.reset();
    if (page < 0 || size_t(page) >= slots_.size()) return Take::Absent;
    std::unique_lock<std::mutex> lk(mu_);
    Slot& s = slots_[size_t(page)];
    auto hand_out = [&] {
        out.buf_ = std::move(s.texels);
        out.charge_ = s.cost;
        out.owner_ = this;
        c_.leased += s.cost;  // still held, until the lease goes
        s.cost = 0;
        s.state = State::Idle;
        remove_ready(page);
        c_.taken++;
    };
    if (s.state == State::Ready) {
        hand_out();
        return Take::Prepared;
    }
    if (s.state == State::Working) {
        // Being read now: what is left of it takes no longer than reading it again here would. The
        // draw claims it, so its result serves this draw even if budget pressure cancelled it.
        claimed_ = page;
        const double t0 = now_seconds();
        done_cv_.wait(lk, [&] { return working_ != page; });
        const double dt = now_seconds() - t0;
        c_.wait_seconds += dt;
        if (waited_seconds) *waited_seconds = dt;
        claimed_ = -1;
        if (s.state != State::Ready) return Take::Absent;  // its read failed: the caller reads it and sees why
        c_.waited++;
        hand_out();
        return Take::Waited;
    }
    if (s.state == State::Queued) {
        // Needed now: the main thread reads it, while the worker goes on with the others.
        auto it = std::find(queue_.begin(), queue_.end(), page);
        if (it != queue_.end()) queue_.erase(it);
        s.state = State::Idle;
        c_.taken_over++;
    }
    return Take::Absent;
}

void Preloader::cancel_all(int keep) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto end = std::remove_if(queue_.begin(), queue_.end(), [&](int q) {
            if (q == keep) return false;
            slots_[size_t(q)].state = State::Idle;
            c_.cancelled++;
            return true;
        });
        queue_.erase(end, queue_.end());
        for (size_t k = ready_.size(); k-- > 0;)
            if (ready_[k] != keep && ready_[k] != claimed_) drop(ready_[k]);
        if (working_ >= 0 && working_ != keep && working_ != claimed_) drop_working_ = true;
        free_pool();
    }
    work_cv_.notify_all();
}

void Preloader::tick(uint64_t frame, uint64_t stale_after, uint64_t pool_after) {
    bool freed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        frame_ = frame;
        for (size_t k = ready_.size(); k-- > 0;) {
            const int r = ready_[k];
            if (slots_[size_t(r)].frame + stale_after < frame) {
                drop(r);
                freed = true;
            }
        }
        for (size_t k = pool_.size(); k-- > 0;)
            if (pool_[k].frame + pool_after < frame) {
                c_.held -= pool_[k].buf.capacity();
                c_.pooled -= pool_[k].buf.capacity();
                pool_.erase(pool_.begin() + std::ptrdiff_t(k));
                freed = true;
            }
    }
    if (freed) work_cv_.notify_all();
}

Preloader::Counters Preloader::counters() const {
    std::lock_guard<std::mutex> lk(mu_);
    return c_;
}

void Preloader::set_test_delay_ms(int ms) {
    std::lock_guard<std::mutex> lk(mu_);
    test_delay_ms_ = ms;
}

void Preloader::set_test_publish_hook(void (*hook)(bool before)) {
    std::lock_guard<std::mutex> lk(mu_);
    test_publish_hook_ = hook;
}

void Preloader::run() {
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
        // The next page, once there is a buffer for it under the cap (a pooled one, or room made by
        // freeing pooled buffers and older triggers' pages).
        std::vector<uint8_t> buf;
        bool reused = false;
        work_cv_.wait(lk, [&] {
            if (stop_) return true;
            if (queue_.empty()) return false;
            const Slot& next = slots_[size_t(queue_.front())];
            return room_for(next.page.texel_bytes(), next.serial, buf, reused);
        });
        if (stop_) {
            if (reused) give_back(std::move(buf), buf.capacity());
            return;
        }
        const int page = queue_.front();
        queue_.erase(queue_.begin());
        Slot& s = slots_[size_t(page)];
        s.state = State::Working;
        working_ = page;
        drop_working_ = false;
        const PreloadPage& pg = s.page;  // the slot's page description never changes
        const size_t need = pg.texel_bytes();
        // Charged from now: a pooled buffer was already, a new one is before it is allocated.
        size_t charge = reused ? buf.capacity() : need;
        if (!reused) c_.held += need;
        c_.peak_held = std::max(c_.peak_held, c_.held);
        const int delay = test_delay_ms_;
        void (*hook)(bool) = test_publish_hook_;
        lk.unlock();

        if (delay > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        const double t0 = now_seconds();
        std::string why;
        bool ok = false;
        try {
            // One buffer, the texels' size: the file is read into its first part and, for RGBA
            // 4444 on PC, expanded in place.
            if (!reused) buf.reserve(need);
            // A regular file right in the pack's folder, of the manifest's size, checked on the
            // handle it is read from (texture_pack_file.h), then its SHA-256 against the manifest.
            if (folder_.read(pg.file, pg.bytes, true, buf, why) == ReadResult::Ok) {
                uint8_t digest[32];
                sha256(buf.data(), buf.size(), digest);
                if (std::memcmp(digest, pg.sha256, 32) == 0) {
                    if (pg.expand_rgba4444) {
                        buf.resize(need);  // within the capacity: no allocation
                        expand_rgba4444_in_place(buf.data(), pg.bytes / 2);
                    }
                    ok = true;
                }
            }
        } catch (const std::bad_alloc&) {
            ok = false;
        }
        const double dt = now_seconds() - t0;
        if (ok && hook) hook(true);

        // Publishing allocates nothing: the slot and ready_'s room were made with the preloader.
        lk.lock();
        c_.worker_seconds += dt;
        working_ = -1;
        if (buf.capacity() != charge) {
            // A buffer of another size than charged (a read that reallocated): charge what it is.
            c_.held = c_.held - charge + buf.capacity();
            charge = buf.capacity();
            c_.peak_held = std::max(c_.peak_held, c_.held);
        }
        const bool keep = !stop_ && (!drop_working_ || claimed_ == page);
        if (!ok) {
            // A cache miss: the reservation goes, and a draw waiting for it reads the page itself.
            c_.failed++;
            s.state = State::Idle;
            give_back(std::move(buf), charge);
        } else if (!keep) {
            c_.wasted++;
            c_.wasted_bytes += charge;
            s.state = State::Idle;
            give_back(std::move(buf), charge);
        } else {
            if (drop_working_) c_.reclaimed++;
            s.texels = std::move(buf);
            s.cost = charge;
            s.frame = frame_;
            s.order = ++made_;
            s.state = State::Ready;
            ready_.push_back(page);  // within the capacity reserved for every page
            c_.prepared++;
        }
        drop_working_ = false;
        done_cv_.notify_all();
        if (ok && hook) hook(false);
    }
}

}  // namespace radical::render::texture_pack
