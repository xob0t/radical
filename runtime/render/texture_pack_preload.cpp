// Reading a texture pack's pages ahead (texture_pack_preload.h).
#include "render/texture_pack_preload.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstring>
#include <new>
#include <thread>

#include <lz4.h>

#include "core/foreground_io.h"
#include "core/sha256.h"
#include "core/mutex.h"

namespace radical::render::texture_pack {

namespace {

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void release(std::vector<uint8_t>& v) { std::vector<uint8_t>().swap(v); }

size_t add_sat(size_t a, size_t b) { return b > SIZE_MAX - a ? SIZE_MAX : a + b; }

// LZ4_decompress_safe: the bytes decoded, or -1 if the block is malformed or would decode to more
// than out_size. It reads nothing past in + in_size and writes nothing past out + out_size.
long lz4_decode(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size) {
    if (in_size == 0 || in_size > size_t(INT_MAX) || out_size > size_t(INT_MAX)) return -1;
    const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(in), reinterpret_cast<char*>(out), int(in_size), int(out_size));
    return n < 0 ? -1 : long(n);
}

}  // namespace

bool lz4_decode_exact(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size) {
    const long n = lz4_decode(in, in_size, out, out_size);
    return n >= 0 && size_t(n) == out_size;
}

ReadResult read_page(const PackFolder& folder, const PreloadPage& pg, std::vector<uint8_t>& texels,
                     std::vector<uint8_t>& packed, std::string& why, PageTimes& times, const ReadGate* gate) {
    times = PageTimes();
    const size_t need = pg.texel_bytes();
    // The texels' buffer first: with no memory for it, nothing is read.
    try {
        texels.reserve(need);
    } catch (const std::bad_alloc&) {
        why = "no memory for its " + std::to_string((unsigned long long)need) + " bytes of texels";
        return ReadResult::NoMemory;
    }
    // Read the stored range into the texels' buffer when the page is uncompressed.
    std::vector<uint8_t>& file = pg.lz4 ? packed : texels;
    ReadTimes rt;
    const ReadResult rr = folder.read_at(pg.container, pg.offset, pg.stored, file, why, gate, &rt);
    times.read = rt.read;
    times.gated = rt.gated;
    if (rr != ReadResult::Ok) {
        texels.clear();
        return rr;
    }
    // The stored bytes match the manifest before anything decodes them.
    uint8_t digest[32];
    double t0 = now_seconds();
    sha256(file.data(), file.size(), digest);
    times.hash = now_seconds() - t0;
    if (std::memcmp(digest, pg.sha256, 32) != 0) {
        why = "not the page the manifest describes (SHA-256 " + hex(digest, 32) + ")";
        texels.clear();
        return ReadResult::Invalid;
    }
    t0 = now_seconds();
    if (pg.lz4) {
        texels.resize(pg.bytes);  // within the capacity reserved
        const long n = lz4_decode(packed.data(), packed.size(), texels.data(), texels.size());
        if (n < 0 || size_t(n) != pg.bytes) {
            why = n < 0 ? "its LZ4 block is malformed or decodes to more than its " + std::to_string(pg.bytes) + " bytes"
                        : "its LZ4 block decodes to " + std::to_string(n) + " bytes, not its " + std::to_string(pg.bytes);
            texels.clear();
            return ReadResult::Invalid;
        }
    }
    if (pg.expand_rgba4444) {
        texels.resize(need);  // within the capacity reserved
        expand_rgba4444_in_place(texels.data(), pg.bytes / 2);
    }
    times.decode = now_seconds() - t0;
    return ReadResult::Ok;
}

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

Prepared::Prepared(Prepared&& o) noexcept : owner_(o.owner_), buf_(std::move(o.buf_)), charge_(o.charge_), times_(o.times_) {
    o.owner_ = nullptr;
    o.charge_ = 0;
}

Prepared& Prepared::operator=(Prepared&& o) noexcept {
    if (this != &o) {
        reset();
        owner_ = o.owner_;
        buf_ = std::move(o.buf_);
        charge_ = o.charge_;
        times_ = o.times_;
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
    times_ = PageTimes();
}

// --- Preloader -------------------------------------------------------------------------------

Preloader::Preloader(const PackFolder& folder, std::vector<PreloadPage> pages, size_t cap) : folder_(folder), cap_(cap) {
    gate_.owner = this;
    slots_.resize(pages.size());
    for (size_t i = 0; i < pages.size(); i++) slots_[i].page = std::move(pages[i]);
    queue_.reserve(slots_.size());
    ready_.reserve(slots_.size());
    pool_.reserve(kPoolBuffers);
}

Preloader::~Preloader() { stop(); }

bool Preloader::start() {
    std::lock_guard<platform::Mutex> lk(mu_);
    if (started_) return true;
    if (stop_) return false;
    // The worker waits for this lock before it looks at anything.
    started_ = thread_.start("radical_tp_preload", [this] { run(); }, platform::NativeThread::kDefaultStack,
                             kThreadPriority, kThreadAffinity);
    return started_;
}

void Preloader::stop() {
    {
        std::lock_guard<platform::Mutex> lk(mu_);
        stop_ = true;
        main_io_ = false;
        c_.cancelled += queue_.size();
        for (int q : queue_) slots_[size_t(q)].state = State::Idle;
        queue_.clear();
        if (working_ >= 0) drop_working_ = true;
    }
    work_cv_.notify_all();
    io_cv_.notify_all();
    thread_.join();
    std::lock_guard<platform::Mutex> lk(mu_);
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
    if (!stop_ && capacity > 0 && pool_.size() < kPoolBuffers && fits_budget(cap_, c_.held, main_held_, capacity)) {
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
        std::lock_guard<platform::Mutex> lk(mu_);
        c_.leased -= charge;
        give_back(std::move(buf), charge);
    }
    work_cv_.notify_one();  // room for the next one
}

namespace {

// Which prepared page goes first when room is short: the lower band's (a group named for later) before the
// upper band's (a draw's group, a group named for now), and within a band the oldest made. True if a goes before b.
bool drops_before(uint64_t serial_a, uint64_t order_a, uint64_t serial_b, uint64_t order_b) {
    const bool upper_a = serial_a >= Preloader::kUpperBand, upper_b = serial_b >= Preloader::kUpperBand;
    if (upper_a != upper_b) return !upper_a;
    return order_a < order_b;
}

}  // namespace

int Preloader::first_to_drop(uint64_t below) const {
    int best = -1;
    for (int r : ready_) {
        const Slot& s = slots_[size_t(r)];
        if (r == claimed_ || s.serial >= below) continue;
        if (best < 0 || drops_before(s.serial, s.order, slots_[size_t(best)].serial, slots_[size_t(best)].order)) best = r;
    }
    return best;
}

bool Preloader::room_for(size_t need, size_t extra, uint64_t serial, std::vector<uint8_t>& reuse, bool& reused) {
    // A pooled buffer of exactly the texels' size. A prepared page is then charged its texels' bytes, as a
    // trigger's lead counts it (texture_pack::preload_group): a bigger buffer (the pool used to lend one of up to
    // twice the page's size) charged the excess too, and a group that fit its lead could stop the queue behind
    // its own prepared pages, with no older trigger's page left to drop.
    reused = false;
    size_t best = pool_.size();
    for (size_t k = 0; k < pool_.size(); k++)
        if (pool_[k].buf.capacity() == need) {
            best = k;
            break;
        }
    // A pooled buffer is charged already; a new one, and the compressed bytes, aren't. A main-thread
    // read in progress is charged beside them (begin_main_read).
    const bool has_exact = best < pool_.size();
    const uint64_t more = uint64_t(has_exact ? 0 : need) + uint64_t(extra);
    // Check whether enough can be reclaimed before touching the pool or any prepared page:
    // room_for runs as the condition-variable wait predicate, so evicting before returning false
    // would destroy valid pages on every wakeup.
    if (!fits_budget(cap_, c_.held, main_held_, more)) {
        uint64_t reclaimable = 0;
        for (size_t k = 0; k < pool_.size(); k++)
            if (k != best) reclaimable += pool_[k].buf.capacity();
        for (int r : ready_) {
            const Slot& s = slots_[size_t(r)];
            if (r != claimed_ && s.serial < serial) reclaimable += s.cost;
        }
        if (!fits_budget(cap_, uint64_t(c_.held) - reclaimable, main_held_, more)) return false;
    }
    uint64_t pooled_frame = 0;
    if (has_exact) {
        reuse = std::move(pool_[best].buf);
        pooled_frame = pool_[best].frame;
        c_.pooled -= reuse.capacity();
        pool_.erase(pool_.begin() + std::ptrdiff_t(best));
        reused = true;
    }
    while (!fits_budget(cap_, c_.held, main_held_, more)) {
        if (!pool_.empty()) {
            c_.held -= pool_.back().buf.capacity();
            c_.pooled -= pool_.back().buf.capacity();
            pool_.pop_back();
            continue;
        }
        // Pages prepared for older triggers: the lower band's first, then the oldest made.
        const int victim = first_to_drop(serial);
        if (victim < 0) {
            if (reused) {
                // Back where it was: the pool had room for it a moment ago, so this doesn't allocate.
                c_.pooled += reuse.capacity();
                pool_.push_back(Pooled{std::move(reuse), pooled_frame});
                reused = false;
            }
            return false;
        }
        c_.replaced++;
        drop(victim);
    }
    if (reused) c_.pool_reuses++;
    return true;
}

void Preloader::begin_main_read(size_t bytes) {
    std::unique_lock<platform::Mutex> lk(mu_);
    main_held_ = bytes;
    c_.main_held = bytes;
    c_.main_reads++;
    bool yielded = false;
    // The main read comes first: what the preloader holds gives way until both fit the cap, or
    // nothing of the preloader's is left (a main read bigger than the cap goes ahead alone).
    while (!fits_budget(cap_, c_.held, main_held_)) {
        if (!pool_.empty()) {
            c_.held -= pool_.back().buf.capacity();
            c_.pooled -= pool_.back().buf.capacity();
            pool_.pop_back();
            yielded = true;
            continue;
        }
        const int victim = first_to_drop(UINT64_MAX);  // the lower band's first, then the oldest made
        if (victim >= 0) {
            c_.main_dropped++;
            drop(victim);
            yielded = true;
            continue;
        }
        if (working_ >= 0) {
            // Its buffers are allocated already: wait for the read to end, then drop what it made.
            const int w = working_;
            const double t0 = now_seconds();
            done_cv_.wait(lk, [&] { return working_ != w; });
            c_.main_drains++;
            c_.main_drain_seconds += now_seconds() - t0;
            yielded = true;
            continue;
        }
        break;  // only leases are left (none while the main thread reads), or nothing
    }
    if (yielded) c_.main_yields++;
    c_.peak_with_main = std::max(c_.peak_with_main, add_sat(c_.held, main_held_));
}

void Preloader::end_main_read() {
    {
        std::lock_guard<platform::Mutex> lk(mu_);
        main_held_ = 0;
        c_.main_held = 0;
    }
    work_cv_.notify_one();  // room for the worker's next read
}

void Preloader::begin_main_io() {
    std::unique_lock<platform::Mutex> lk(mu_);
    main_io_ = true;
    c_.main_io++;
    // From now the worker starts no call (Gate::enter). One it started before, perhaps preempted
    // between the gate and the device, is waited for: it is one piece of a read, or one open or
    // close, and it takes no lock until it leaves, so the wait is bounded by that call.
    if (!yield_ || !worker_io_) return;
    const double t0 = now_seconds();
    io_cv_.wait(lk, [&] { return !yield_ || !worker_io_; });
    c_.main_io_waited++;
    c_.main_io_wait_seconds += now_seconds() - t0;
}

void Preloader::end_main_io() {
    {
        std::lock_guard<platform::Mutex> lk(mu_);
        main_io_ = false;
    }
    io_cv_.notify_all();
}

void Preloader::set_yield(bool on) {
    {
        std::lock_guard<platform::Mutex> lk(mu_);
        yield_ = on;
    }
    io_cv_.notify_all();
}

void Preloader::Gate::enter() const {
    Preloader& p = *owner;
    void (*hook)() = nullptr;
    {
        std::unique_lock<platform::Mutex> lk(p.mu_);
        if (p.yield_ && p.main_io_ && !p.stop_) {
            const double t0 = now_seconds();
            p.io_cv_.wait(lk, [&] { return !p.yield_ || !p.main_io_ || p.stop_; });
            p.c_.worker_gated++;
            p.c_.worker_gated_seconds += now_seconds() - t0;
        }
        // Under the lock begin_main_io checks: from here until leave() the main thread knows a call
        // of the worker's is in flight.
        p.worker_io_ = true;
        hook = p.test_io_hook_;
    }
    if (hook) hook();
}

void Preloader::Gate::leave() const {
    Preloader& p = *owner;
    {
        std::lock_guard<platform::Mutex> lk(p.mu_);
        p.worker_io_ = false;
    }
    p.io_cv_.notify_all();
}

Preloader::Batch::Batch(Preloader& preloader) : p_(preloader), lk_(preloader.mu_) {}

Preloader::Batch::~Batch() {
    const bool notify = notify_;
    lk_.unlock();
    if (notify) p_.work_cv_.notify_one();
}

void Preloader::Batch::pending_pages(std::vector<int>& out, uint64_t min_serial, uint64_t min_ready_frame) const {
    p_.pending_pages_locked(out, min_serial, min_ready_frame);
}

bool Preloader::Batch::pending(int page, uint64_t* serial, uint64_t* ready_frame) const {
    return p_.pending_locked(page, serial, ready_frame);
}

Preloader::Enqueued Preloader::Batch::claim(int page, uint64_t serial, bool take_over) {
    return p_.claim_locked(page, serial, take_over, notify_);
}

bool Preloader::enqueue(int page, uint64_t serial) { return claim(page, serial, false) != Enqueued::No; }

Preloader::Enqueued Preloader::claim_locked(int page, uint64_t serial, bool take_over, bool& should_notify) {
    if (page < 0 || size_t(page) >= slots_.size()) return Enqueued::No;
    Slot& s = slots_[size_t(page)];
    if (!fits_budget(cap_, s.page.texel_bytes(), s.page.packed_bytes()) || s.page.bytes == 0) return Enqueued::No;
    if (stop_ || !started_) return Enqueued::No;
    Enqueued result = Enqueued::Queued;
    if (s.state != State::Idle) {
        if (working_dropped_locked(page)) {
            // Cancelled in-flight read: treat it as unowned and adopt it for this trigger whatever its stale
            // serial or take_over, so the worker publishes the result instead of discarding it.
            drop_working_ = false;
            s.serial = serial;
            c_.adopted++;
            return Enqueued::Adopted;
        }
        if (!take_over || s.serial >= serial) return Enqueued::No;
        if (s.state != State::Queued) {
            // Being read or prepared for an older trigger: it is this one's now, so it is dropped no sooner than this
            // trigger's own pages (room_for, begin_main_read) and counted in its band (pending_pages).
            s.serial = serial;
            if (s.state == State::Ready) s.frame = frame_;
            c_.adopted++;
            return Enqueued::Adopted;
        }
        // Queued for an older trigger: moved up to this one's place (removed first, so the queue still holds each
        // page once and never grows).
        queue_.erase(std::find(queue_.begin(), queue_.end(), page));
        c_.promoted++;
        result = Enqueued::Promoted;
    } else {
        c_.queued++;
    }
    // Behind its own trigger's and newer ones, ahead of older ones. Each page is in the queue at
    // most once, so it never outgrows the capacity reserved for every page.
    auto at = std::find_if(queue_.begin(), queue_.end(), [&](int q) { return slots_[size_t(q)].serial < serial; });
    queue_.insert(at, page);
    s.state = State::Queued;
    s.serial = serial;
    should_notify = true;
    return result;
}

Preloader::Enqueued Preloader::claim(int page, uint64_t serial, bool take_over) {
    Batch b(*this);
    return b.claim(page, serial, take_over);
}

bool Preloader::pending_locked(int page, uint64_t* serial, uint64_t* ready_frame) const {
    if (page < 0 || size_t(page) >= slots_.size()) return false;
    const Slot& s = slots_[size_t(page)];
    if (s.state == State::Idle || working_dropped_locked(page)) {
        if (serial) *serial = 0;
        if (ready_frame) *ready_frame = 0;
        return false;
    }
    if (serial) *serial = s.serial;
    if (ready_frame) *ready_frame = s.state == State::Ready ? s.frame : UINT64_MAX;
    return true;
}

bool Preloader::pending(int page, uint64_t* serial, uint64_t* ready_frame) const {
    std::lock_guard<platform::Mutex> lk(mu_);
    return pending_locked(page, serial, ready_frame);
}

bool Preloader::idle() const {
    std::lock_guard<platform::Mutex> lk(mu_);
    return queue_.empty() && working_ < 0;
}

bool Preloader::has_work() const {
    std::lock_guard<platform::Mutex> lk(mu_);
    return !queue_.empty() || working_ >= 0 || !ready_.empty() || !pool_.empty();
}

void Preloader::pending_pages_locked(std::vector<int>& out, uint64_t min_serial, uint64_t min_ready_frame) const {
    out.clear();
    for (int r : ready_)
        if (slots_[size_t(r)].serial >= min_serial && slots_[size_t(r)].frame >= min_ready_frame) out.push_back(r);
    if (working_ >= 0 && !working_dropped_locked(working_) && slots_[size_t(working_)].serial >= min_serial)
        out.push_back(working_);
    for (int q : queue_)
        if (slots_[size_t(q)].serial >= min_serial) out.push_back(q);
}

void Preloader::pending_pages(std::vector<int>& out, uint64_t min_serial, uint64_t min_ready_frame) const {
    std::lock_guard<platform::Mutex> lk(mu_);
    pending_pages_locked(out, min_serial, min_ready_frame);
}

Preloader::Take Preloader::take(int page, Prepared& out, double* waited_seconds) {
    if (waited_seconds) *waited_seconds = 0;
    out.reset();
    if (page < 0 || size_t(page) >= slots_.size()) return Take::Absent;
    std::unique_lock<platform::Mutex> lk(mu_);
    Slot& s = slots_[size_t(page)];
    auto hand_out = [&] {
        out.buf_ = std::move(s.texels);
        out.charge_ = s.cost;
        out.times_ = s.times;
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
        // The frame waits for this read as for one of its own: readers ahead of need (audio primes) give way to it,
        // and to the quiet spell after it (core/foreground_io.h).
        const io::ForegroundRead frame_waits;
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
        std::lock_guard<platform::Mutex> lk(mu_);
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
        std::lock_guard<platform::Mutex> lk(mu_);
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
    std::lock_guard<platform::Mutex> lk(mu_);
    return c_;
}

void Preloader::set_test_paused(bool paused) {
    {
        std::lock_guard<platform::Mutex> lk(mu_);
        test_paused_ = paused;
    }
    work_cv_.notify_all();
}

void Preloader::set_test_delay_ms(int ms) {
    std::lock_guard<platform::Mutex> lk(mu_);
    test_delay_ms_ = ms;
}

void Preloader::set_test_read_hook(void (*hook)(int page)) {
    std::lock_guard<platform::Mutex> lk(mu_);
    test_read_hook_ = hook;
}

int Preloader::test_claimed() const {
    std::lock_guard<platform::Mutex> lk(mu_);
    return claimed_;
}

void Preloader::set_test_publish_hook(void (*hook)(bool before)) {
    std::lock_guard<platform::Mutex> lk(mu_);
    test_publish_hook_ = hook;
}

void Preloader::set_test_io_hook(void (*hook)()) {
    std::lock_guard<platform::Mutex> lk(mu_);
    test_io_hook_ = hook;
}

void Preloader::run() {
    std::unique_lock<platform::Mutex> lk(mu_);
    for (;;) {
        // The next page, once there is a buffer for it under the cap (a pooled one, or room made by
        // freeing pooled buffers and older triggers' pages).
        std::vector<uint8_t> buf;
        bool reused = false;
        work_cv_.wait(lk, [&] {
            if (stop_) return true;
            if (queue_.empty() || test_paused_) return false;
            const Slot& next = slots_[size_t(queue_.front())];
            return room_for(next.page.texel_bytes(), next.page.packed_bytes(), next.serial, buf, reused);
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
        const size_t need = pg.texel_bytes(), extra = pg.packed_bytes();
        // Charged from now: a pooled buffer was already, a new one is before it is allocated, and so
        // are the compressed bytes (until they are decoded).
        size_t charge = reused ? buf.capacity() : need;
        c_.held += (reused ? 0 : need) + extra;
        c_.peak_held = std::max(c_.peak_held, c_.held);
        c_.peak_with_main = std::max(c_.peak_with_main, add_sat(c_.held, main_held_));
        const int delay = test_delay_ms_;
        void (*read_hook)(int) = test_read_hook_;
        void (*hook)(bool) = test_publish_hook_;
        lk.unlock();

        if (read_hook) read_hook(page);
        if (delay > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        std::string why;
        bool ok = false;
        PageTimes times;
        {
            // The texels' buffer (the file is read into its first part, or an LZ4 block decoded
            // into it, and on PC RGBA 4444 expanded in place), and one for the compressed bytes,
            // freed once they are decoded. The same read, checks and decode as the main thread's.
            std::vector<uint8_t> packed;
            try {
                ok = read_page(folder_, pg, buf, packed, why, times, &gate_) == ReadResult::Ok;
            } catch (const std::bad_alloc&) {
                ok = false;
            }
        }
        if (ok && hook) hook(true);

        // Publishing allocates nothing: the slot and ready_'s room were made with the preloader.
        lk.lock();
        c_.held -= extra;  // the compressed bytes are freed
        c_.worker_seconds += times.total();
        c_.worker_read_seconds += times.read;
        c_.worker_hash_seconds += times.hash;
        c_.worker_decode_seconds += times.decode;
        working_ = -1;
        if (buf.capacity() != charge) {
            // A buffer of another size than charged (a read that reallocated): charge what it is.
            c_.held = c_.held - charge + buf.capacity();
            charge = buf.capacity();
            c_.peak_held = std::max(c_.peak_held, c_.held);
            c_.peak_with_main = std::max(c_.peak_with_main, add_sat(c_.held, main_held_));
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
            s.times = times;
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
