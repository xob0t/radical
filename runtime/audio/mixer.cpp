#include "audio/mixer.h"
#include "audio/fp_flush.h"
#include "audio/sample_kernels.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <optional>
#include <thread>
#include <utility>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include "audio/worker_log.h"
#include "core/foreground_io.h"
#include "core/log.h"
#include "core/mutex.h"

namespace radical::audio {

// --- RingBufferPool -------------------------------------------------------------------------------

RingBufferPool::RingBufferPool(size_t max_buffers, size_t max_floats_per_buffer, size_t max_total_bytes)
    : max_buffers_(max_buffers),
      max_floats_per_buffer_(max_floats_per_buffer),
      max_total_bytes_(max_total_bytes),
      slots_(max_buffers) {}

RingBufferPool::~RingBufferPool() { clear(); }

size_t RingBufferPool::round_up_floats(size_t needed_floats) const noexcept {
    if (needed_floats == 0 || needed_floats >= max_floats_per_buffer_) return needed_floats;
    constexpr size_t kQuantum = 4096;  // 16 KiB slab quantum so varied clip lengths share reusable rings
    const size_t rem = needed_floats % kQuantum;
    const size_t rounded = rem == 0 ? needed_floats : needed_floats + (kQuantum - rem);
    return std::min(rounded, max_floats_per_buffer_);
}

std::vector<float> RingBufferPool::acquire(size_t needed_floats) {
    std::vector<float> out;
    if (needed_floats == 0) return out;
    bool hit = false;
    {
        std::lock_guard<platform::Mutex> lock(mutex_);
        acquires_++;
        const size_t max_fit = needed_floats > (SIZE_MAX / 2) ? SIZE_MAX : std::max<size_t>(needed_floats * 2, 16384);
        size_t best = SIZE_MAX;
        size_t best_cap = SIZE_MAX;
        for (size_t i = 0; i < count_; ++i) {
            const size_t cap = slots_[i].capacity();
            if (cap >= needed_floats && cap <= max_fit && cap < best_cap) {
                best = i;
                best_cap = cap;
            }
        }
        if (best != SIZE_MAX) {
            out = std::move(slots_[best]);
            pooled_bytes_ -= out.capacity() * sizeof(float);
            slots_[best] = std::move(slots_[--count_]);
            hits_++;
            hit = true;
        } else {
            misses_++;
        }
    }
    if (hit) {
        // out.capacity() >= needed_floats is guaranteed: resize() touches no allocator.
        out.resize(needed_floats);
        return out;
    }
    const size_t alloc_floats = round_up_floats(needed_floats);
    out.reserve(alloc_floats);
    out.resize(needed_floats);
    return out;
}

void RingBufferPool::release(std::vector<float>&& buf) noexcept {
    const size_t cap = buf.capacity();
    if (cap == 0) return;
    const size_t bytes = cap * sizeof(float);
    std::vector<float> discard;  // destroyed outside mutex_
    {
        std::lock_guard<platform::Mutex> lock(mutex_);
        returns_++;
        if (cap > max_floats_per_buffer_) {
            dropped_oversize_++;
            discard = std::move(buf);
        } else if (count_ < max_buffers_ && bytes <= max_total_bytes_ && pooled_bytes_ <= max_total_bytes_ - bytes) {
            buf.clear();  // O(1), preserves capacity, no alloc/free
            slots_[count_++] = std::move(buf);
            pooled_bytes_ += bytes;
        } else {
            dropped_full_++;
            discard = std::move(buf);
        }
    }
}

void RingBufferPool::clear() noexcept {
    std::vector<std::vector<float>> doomed;
    try {
        doomed.reserve(max_buffers_);
    } catch (...) {
        for (;;) {
            std::vector<float> one;
            {
                std::lock_guard<platform::Mutex> lock(mutex_);
                if (count_ == 0) break;
                one = std::move(slots_[--count_]);
                pooled_bytes_ -= one.capacity() * sizeof(float);
            }
        }
        return;
    }
    {
        std::lock_guard<platform::Mutex> lock(mutex_);
        for (size_t i = 0; i < count_; ++i) doomed.push_back(std::move(slots_[i]));
        count_ = 0;
        pooled_bytes_ = 0;
    }
}

RingBufferPool::Stats RingBufferPool::stats() const {
    std::lock_guard<platform::Mutex> lock(mutex_);
    return Stats{acquires_, hits_, misses_, returns_, dropped_full_, dropped_oversize_, count_, pooled_bytes_};
}

// --- Stream ---------------------------------------------------------------------------------------

Stream::Stream(std::shared_ptr<const ClipAudio> clip, std::unique_ptr<Decoder> decoder, size_t capacity_frames,
               bool loop_)
    : Stream(clip, std::move(decoder), capacity_frames, loop_, clip ? clip->mixer_decodable() : false) {}

Stream::Stream(std::shared_ptr<const ClipAudio> clip, std::unique_ptr<Decoder> decoder, size_t capacity_frames,
               bool loop_, bool mixer_decodable, std::weak_ptr<RingBufferPool> ring_pool)
    : clip_(std::move(clip)),
      decoder_(std::move(decoder)),
      channels_(clip_->channels()),
      mixer_decodable_(mixer_decodable),
      capacity_(capacity_frames),
      ring_pool_(std::move(ring_pool)) {
    const size_t needed = capacity_ * size_t(channels_);
    if (auto pool = ring_pool_.lock()) ring_ = pool->acquire(needed);
    else ring_.resize(needed);
    loop.store(loop_);
    position_ = decoder_->position();
    requested_frame_ = position_;
    first_frame_.store(position_, std::memory_order_relaxed);
    state_.store(kOpened, std::memory_order_release);
}

Stream::Stream(std::shared_ptr<const ClipAudio> clip, int64_t frame, bool loop_, Owner owner, bool prewarm,
               std::weak_ptr<RingBufferPool> ring_pool)
    : clip_(std::move(clip)),
      channels_(clip_->channels()),
      owner_(owner),
      requested_frame_(frame),
      first_frame_(frame),
      prewarm_state_(uint8_t(prewarm ? PrewarmState::Queued : PrewarmState::Live)),
      ring_pool_(std::move(ring_pool)) {
    loop.store(loop_);
}

namespace {
// At 1:1 rate, on-time start_time() rounds the scheduled frame so clip frames sit on exact output frames.
// Apply the exact same rounding to late-open catch-up so late and on-time PlayScheduled match bit-for-bit.
inline double effective_catch_up_due(double due, bool scheduled, double pitch, int clip_rate, int mixer_rate) {
    if (scheduled && pitch == 1.0 && clip_rate == mixer_rate) return std::round(due);
    return due;
}

// Unscheduled late-open catch-up applies to looping clips (>= 2 s) and long music-length tracks (>= 10 s),
// never to unscheduled non-looping one-shot SFX (< 10 s, e.g. 3.36 s death/stinger clips) whose attack
// transients must stay intact even when worker/disk open latency exceeds one DSP block.
constexpr int64_t kLongLoopCatchUpSeconds = 2;
constexpr int64_t kLongOneShotCatchUpSeconds = 10;
inline bool is_catch_up_clip(int64_t length_frames, int clip_rate, bool loop) {
    if (clip_rate <= 0) return false;
    const int64_t threshold = loop ? kLongLoopCatchUpSeconds : kLongOneShotCatchUpSeconds;
    return length_frames >= int64_t(clip_rate) * threshold;
}
}  // namespace

void Stream::configure_catch_up(double due_frame, double pitch, bool scheduled, uint64_t bus_pitch_gen, bool paused,
                                std::shared_ptr<SourceShared> src) {
    catch_up_pitch_.store(pitch, std::memory_order_relaxed);
    catch_up_ever_paused_.store(paused || !std::isfinite(pitch) || pitch <= 0.0, std::memory_order_relaxed);
    catch_up_bus_gen_ = bus_pitch_gen;
    catch_up_src_gen_ = src ? src->catch_up_gen.load(std::memory_order_acquire) : 0;
    catch_up_src_ = std::move(src);
    catch_up_scheduled_ = scheduled;
    catch_up_due_.store(due_frame, std::memory_order_release);
}

void Stream::request_reseek(int64_t target_frame, int64_t total_missed, uint32_t resume_block) {
    reseek_frame_.store(target_frame, std::memory_order_relaxed);
    reseek_skipped_.store(total_missed, std::memory_order_relaxed);
    resume_block_.store(resume_block, std::memory_order_relaxed);
    state_.store(kReseeking, std::memory_order_release);
}

bool Stream::reseek_on_worker(size_t prefill, size_t full_capacity) {
    if (state_.load(std::memory_order_acquire) != kReseeking) return false;
    auto abandoned = [&] {
        return cancelled.load(std::memory_order_acquire) || released.load(std::memory_order_acquire);
    };
    if (abandoned()) {
        // Leave state_ unchanged (do not publish kFailed): Stop/Play/SetStream owns voice
        // retirement or replacement, so a concurrent mix_block() must not retire the voice
        // before SetStream arrives.
        return false;
    }
    const int64_t target = reseek_frame_.load(std::memory_order_acquire);
    const int64_t skipped = reseek_skipped_.load(std::memory_order_acquire);
    if (target >= 0) try_upgrade_to_decoded(target);
    if (!decoder_ || target < 0 || !decoder_->seek(target)) {
        if (!abandoned()) fail();
        return false;
    }
    // Clear finished_/error_ BEFORE resetting ring counters so a concurrent drained() check can never
    // observe an empty, finished stream even transiently.
    finished_.store(false, std::memory_order_release);
    error_.store(false, std::memory_order_release);
    read_.store(0, std::memory_order_relaxed);
    write_.store(0, std::memory_order_relaxed);
    if (full_capacity > capacity_) expand_ring(full_capacity);
    position_ = decoder_->position();
    first_frame_.store(position_, std::memory_order_release);
    catch_up_skipped_.store(skipped, std::memory_order_release);
    const size_t want = std::min(capacity_, prefill);
    if (want > 0) {
        const Codec c = clip_->codec();
        const bool compressed = !mixer_decodable_ && !decoded_upgraded_.load(std::memory_order_relaxed) &&
                                (c == Codec::Vorbis || c == Codec::IMAADPCM);
        const size_t step = compressed ? size_t(Mixer::kCompressedWorkerFillFrames) : want;
        size_t rem = want;
        while (rem > 0) {
            if (abandoned()) return false;
            const int64_t chunk = int64_t(std::min<size_t>(rem, step));
            const size_t got = fill(chunk);
            if (got == 0 || error_.load(std::memory_order_acquire)) break;
            rem = rem > got ? rem - got : 0;
            if (rem > 0) platform::yield_thread();
        }
    }
    if (error_.load(std::memory_order_acquire)) {
        if (!abandoned()) fail();
        return false;
    }
    if (abandoned()) return false;
    prefill_skipped_.store(false, std::memory_order_release);
    state_.store(kOpened, std::memory_order_release);
    return true;
}

void Stream::expand_ring(size_t full_capacity) {
    if (full_capacity <= capacity_ || channels_ <= 0 || full_capacity > SIZE_MAX / size_t(channels_)) return;
    const size_t needed = full_capacity * size_t(channels_);
    // Precondition: exclusive ownership (read_ == 0 and write_ <= capacity_), so existing decoded
    // prefill frames sit contiguously at ring_[0 .. write_ * channels_) and remain valid in place.
    try {
        if (ring_.capacity() >= needed) {
            ring_.resize(needed);
        } else if (auto pool = ring_pool_.lock()) {
            std::vector<float> next = pool->acquire(needed);
            const size_t held = std::min(write_.load(std::memory_order_relaxed), capacity_) * size_t(channels_);
            if (held > 0 && held <= ring_.size()) std::memcpy(next.data(), ring_.data(), held * sizeof(float));
            std::vector<float> old = std::move(ring_);
            ring_ = std::move(next);
            pool->release(std::move(old));
        } else {
            ring_.resize(needed);
        }
        capacity_ = full_capacity;
    } catch (const std::bad_alloc&) {
        // Keep the compact prefill capacity on low heap; the stream remains valid and playable.
    }
}

DecodeTally& decode_tally() {
    static DecodeTally* t = new DecodeTally();  // never destroyed: workers may still fill while statics go
    return *t;
}

Stream::~Stream() {
    if (state_.load(std::memory_order_relaxed) == kOpened && !mixer_decodable_ &&
        !decoded_upgraded_.load(std::memory_order_relaxed)) {
        DecodeTally& t = decode_tally();
        const uint64_t frames = write_.load(std::memory_order_relaxed) - read_.load(std::memory_order_relaxed);
        t.unplayed.fetch_add(frames * 1000000 / uint64_t(std::max(1, clip_->rate())), std::memory_order_relaxed);
        t.streams.fetch_add(1, std::memory_order_relaxed);
    }
    if (ring_.capacity() > 0) {
        if (auto pool = ring_pool_.lock()) pool->release(std::move(ring_));
    }
}

namespace {
std::atomic<uint64_t> g_stream_report_epoch{0};
inline void bump_stream_report_epoch() { g_stream_report_epoch.fetch_add(1, std::memory_order_release); }
}  // namespace

uint64_t Stream::report_epoch() { return g_stream_report_epoch.load(std::memory_order_acquire); }

Stream::Opening Stream::open(size_t capacity_frames, size_t prefill, OpenTimes* times, bool from_memory,
                             size_t mixer_capacity_frames, bool publish_opened, const CatchUpClock* catch_up) {
    const double t0 = now_seconds();
    if (!decoder_) {
        // The clip's own format, now that it is read: a frame asked for past its end starts on its last frame, and
        // a voice reads at most kMaxChannels per frame (FSB5 parsing and from_pcm16 refuse more; this guards any
        // other way).
        if (clip_->ready() && (clip_->channels() < 1 || clip_->channels() > kMaxChannels)) {
            report_.fetch_or(kReportChannels, std::memory_order_release);
            bump_stream_report_epoch();
            fail();
            if (times) times->ok = false;
            return Opening::Failed;
        }
        const int64_t len = clip_->length();
        const int64_t clamped = std::clamp<int64_t>(requested_frame_, 0, std::max<int64_t>(0, len - 1));
        int64_t open_at = clamped;
        if (catch_up && catch_up->mixer_rate > 0) {
            const double due = catch_up_due_.load(std::memory_order_acquire);
            // Skip worker-side seek if the source was ever paused/zero-pitched/changed pitch before open or if bus
            // pitch/routing changed since Play(): open cleanly at `clamped` and let mix_block() apply exact catch-up.
            // Check catch_up_src_ ONLY after due >= 0.0 (acquire) synchronizes with configure_catch_up()'s release store.
            if (due >= 0.0 && !catch_up_ever_paused_.load(std::memory_order_acquire) &&
                catch_up_bus_gen_ == catch_up->bus_pitch_gen &&
                (!catch_up_src_ || catch_up_src_->catch_up_gen.load(std::memory_order_acquire) == catch_up_src_gen_)) {
                const double pitch = catch_up_pitch_.load(std::memory_order_acquire);
                const int clip_rate = clip_->rate();
                const double eff_due =
                    effective_catch_up_due(due, catch_up_scheduled_, pitch, clip_rate, catch_up->mixer_rate);
                if (double(catch_up->now_dsp) > eff_due && std::isfinite(pitch) && pitch > 0.0 && clip_rate > 0 &&
                    len > 0) {
                    const bool loop_now = loop.load(std::memory_order_acquire);
                    const bool long_clip = is_catch_up_clip(len, clip_rate, loop_now);
                    const bool eligible =
                        catch_up_scheduled_ ||
                        (long_clip && (double(catch_up->now_dsp) - eff_due) > double(catch_up->block));
                    if (eligible) {
                        const double ratio = pitch * double(clip_rate) / double(catch_up->mixer_rate);
                        const double missed_d = (double(catch_up->now_dsp) - eff_due) * ratio;
                        if (std::isfinite(missed_d) && missed_d >= 1.0) {
                            constexpr double kInt64MaxD = 9223372036854774784.0;
                            const int64_t missed =
                                missed_d >= kInt64MaxD ? INT64_MAX : int64_t(std::floor(missed_d));
                            // Never discard a clip as past-end without a decoder on the worker thread: a concurrent
                            // pause or pitch drop could still make it playable; mix_block() finishes truly past-end
                            // non-looping voices cleanly without playing a sample.
                            if (loop_now) {
                                open_at = (clamped + (missed % len)) % len;
                                catch_up_skipped_.store(missed, std::memory_order_release);
                            } else if (missed < len - clamped) {
                                open_at = clamped + missed;
                                catch_up_skipped_.store(missed, std::memory_order_release);
                            }
                        }
                    }
                }
            }
        }
        bool mixer_dec = false;
        decoder_ = clip_->open(open_at, &mixer_dec);
        if (!decoder_) {
            fail();
            if (times) times->ok = false;
            return Opening::Failed;
        }
        mixer_decodable_ = mixer_dec;
        channels_ = clip_->channels();
        // Size the ring from the actual `mixer_dec` snapshot bound to decoder_, so a concurrent decode-once
        // eviction or publish between capacity_for() and clip_->open() can never give a Vorbis stream a 4096-frame
        // ring (or over-allocate a stream ring for a decoded-once clip).
        const size_t chosen_capacity =
            (mixer_dec && mixer_capacity_frames > 0) ? mixer_capacity_frames : capacity_frames;
        if (chosen_capacity == 0 || chosen_capacity > SIZE_MAX / size_t(channels_)) {
            fail();
            if (times) times->ok = false;
            return Opening::Failed;
        }
        capacity_ = chosen_capacity;
        const size_t needed = capacity_ * size_t(channels_);
        try {
            if (auto pool = ring_pool_.lock()) ring_ = pool->acquire(needed);
            else ring_.resize(needed);
        } catch (const std::bad_alloc&) {
            decoder_.reset();
            capacity_ = 0;
            fail();
            if (times) times->ok = false;
            return Opening::Failed;
        }
        position_ = decoder_->position();
        first_frame_.store(position_, std::memory_order_release);
    }
    const double t1 = now_seconds();
    // The first part (what an earlier open from memory decoded of it stays: nothing has read the ring yet).
    const size_t want = std::min(capacity_, prefill), had = write_.load(std::memory_order_relaxed);
    bool blocked = false;
    if (want > had) {
        decoder_->set_memory_only(from_memory);
        const Codec c = clip_->codec();
        const bool compressed = !mixer_decodable_ && !decoded_upgraded_.load(std::memory_order_relaxed) &&
                                (c == Codec::Vorbis || c == Codec::IMAADPCM);
        const size_t step = compressed ? size_t(Mixer::kCompressedWorkerFillFrames) : want - had;
        size_t rem = want - had;
        while (rem > 0) {
            const int64_t chunk = int64_t(std::min<size_t>(rem, step));
            const size_t got = fill(chunk);
            if (got == 0 || decoder_->blocked() || error_.load(std::memory_order_acquire)) break;
            rem = rem > got ? rem - got : 0;
            if (rem > 0) platform::yield_thread();
        }
        blocked = decoder_->blocked();
        decoder_->set_memory_only(false);
    }
    if (!mixer_decodable_ && prefill == 0) {
        prefill_skipped_.store(true, std::memory_order_release);
    }
    const size_t first = write_.load(std::memory_order_relaxed);
    if (times) {
        times->frame = first_frame_.load(std::memory_order_relaxed);
        times->decoder_seconds = t1 - t0;
        times->fill_seconds = now_seconds() - t1;
        times->file_seconds = decoder_->file_seconds();
        times->frames = first;
    }
    if (error_.load(std::memory_order_acquire)) {
        fail();
        if (times) times->ok = false;
        return Opening::Failed;
    }
    if (from_memory && blocked && first < want) {
        needs_file_ = true;
        return Opening::NeedsFile;
    }
    if (publish_opened) state_.store(kOpened, std::memory_order_release);
    return Opening::Opened;
}

void Stream::fail() {
    error_.store(true);
    finished_.store(true, std::memory_order_release);
    state_.store(kFailed, std::memory_order_release);
}

bool Stream::low() const {
    if (!opened()) return false;
    if (finished_.load(std::memory_order_relaxed) && (error_.load() || !loop.load())) return false;
    // A long 3 s stream ring is not at risk of underrun with 1.4 s buffered; cap the low-water
    // threshold at 0.5 s so new opens and loader reads aren't throttled during normal steady-state fills.
    const size_t half_second = size_t(std::max(1, clip_->rate()) / 2);
    return available() < std::min<size_t>(capacity_ / 2, half_second);
}

bool Stream::critical() const {
    if (!opened()) return false;
    if (finished_.load(std::memory_order_relaxed) && (error_.load() || !loop.load())) return false;
    // Critically low: below 0.25 s (or a quarter of a short ring). Only hold back a new live open while
    // an active stream is genuinely at risk of underrunning during a disk read.
    const size_t quarter_second = size_t(std::max(1, clip_->rate()) / 4);
    return available() < std::min<size_t>(capacity_ / 4, quarter_second);
}

void Stream::report() {
    const int r = report_.exchange(0, std::memory_order_acquire);
    if (r & kReportDecodeError)
        RERROR("audio", "clip '%s': decode error at frame %lld", clip_->name().c_str(), (long long)report_decode_at_.load());
    if (r & kReportShort)
        RWARN("audio", "clip '%s': data ends at frame %lld of %lld; padding with silence", clip_->name().c_str(),
              (long long)report_short_at_.load(), (long long)clip_->length());
    if (r & kReportChannels)
        RWARN("audio", "clip '%s' has %d channels; not played", clip_->name().c_str(), clip_->channels());
}

bool Stream::wants_fill() const {
    if (!opened()) return false;
    if (finished_.load(std::memory_order_relaxed) && (error_.load() || !loop.load())) return false;
    return capacity_ - available() >= std::min<size_t>(capacity_ / 4, 8192);
}

void Stream::try_upgrade_to_decoded(int64_t frame) {
    if (mixer_decodable_ || decoded_upgraded_.load(std::memory_order_relaxed) || !clip_ || !clip_->decoded()) return;
    if (frame < 0) frame = 0;
    if (auto pcm = clip_->open_mixer_decodable(frame)) {
        decoder_ = std::move(pcm);
        decoded_upgraded_.store(true, std::memory_order_release);
    }
}

size_t Stream::fill(int64_t max_frames) {
    if (error_.load()) return 0;
    const bool tally = !mixer_decodable_ && !decoded_upgraded_.load(std::memory_order_relaxed);
    const double t0 = tally ? now_seconds() : 0.0;
    const size_t total = fill_frames(max_frames);
    if (tally && !decoded_upgraded_.load(std::memory_order_relaxed) && total > 0) {
        DecodeTally& t = decode_tally();
        t.frames.fetch_add(uint64_t(total) * 1000000 / uint64_t(std::max(1, clip_->rate())), std::memory_order_relaxed);
        t.ns.fetch_add(int64_t((now_seconds() - t0) * 1e9), std::memory_order_relaxed);
    }
    return total;
}

size_t Stream::fill_frames(int64_t max_frames) {
    if (!decoder_) return 0;
    const int64_t length = clip_->length();
    size_t w = write_.load(std::memory_order_relaxed);
    size_t room = capacity_ - (w - read_.load(std::memory_order_acquire));
    if (max_frames >= 0) room = std::min(room, size_t(max_frames));
    size_t total = 0;
    while (room > 0) {
        if (position_ >= length) {
            if (!loop.load() || length <= 0) {
                finished_.store(true, std::memory_order_release);
                break;
            }
            try_upgrade_to_decoded(0);
            if (!decoder_->seek(0)) {
                error_.store(true);
                finished_.store(true, std::memory_order_release);
                break;
            }
            position_ = 0;
            finished_.store(false, std::memory_order_release);
        } else {
            try_upgrade_to_decoded(position_);
        }
        const size_t at = w % capacity_;
        const int64_t n = std::min<int64_t>({int64_t(room), int64_t(capacity_ - at), length - position_});
        float* dst = &ring_[at * size_t(channels_)];
        int64_t got = decoder_->read(dst, n);
        if (got <= 0) {
            if (decoder_->blocked()) break;  // from memory only, and the rest is in the file (open)
            if (decoder_->failed()) {
                // Logged by report(), on the main thread: this may be the mixer thread.
                report_decode_at_.store(position_);
                report_.fetch_or(kReportDecodeError, std::memory_order_release);
                bump_stream_report_epoch();
                error_.store(true);
                finished_.store(true, std::memory_order_release);
                break;
            }
            // The data ends before the header's sample count: pad with silence to the length,
            // so positions stay exact.
            if (!warned_short_) {
                warned_short_ = true;
                report_short_at_.store(position_);
                report_.fetch_or(kReportShort, std::memory_order_release);
                bump_stream_report_epoch();
            }
            std::memset(dst, 0, size_t(n) * size_t(channels_) * sizeof(float));
            got = n;
        }
        position_ += got;
        w += size_t(got);
        room -= size_t(got);
        total += size_t(got);
        write_.store(w, std::memory_order_release);
    }
    return total;
}

size_t Stream::read(float* dst, size_t frames) {
    if (frames == 0) return 0;
    size_t r = read_.load(std::memory_order_relaxed);
    const size_t n = std::min(frames, write_.load(std::memory_order_acquire) - r);
    if (n == 0) return 0;
    for (size_t done = 0; done < n;) {
        const size_t at = (r + done) % capacity_;
        const size_t k = std::min(n - done, capacity_ - at);
        std::memcpy(dst + done * size_t(channels_), &ring_[at * size_t(channels_)], k * size_t(channels_) * sizeof(float));
        done += k;
    }
    read_.store(r + n, std::memory_order_release);
    return n;
}

size_t Stream::skip(size_t frames) {
    if (frames == 0) return 0;
    const size_t r = read_.load(std::memory_order_relaxed);
    const size_t n = std::min(frames, write_.load(std::memory_order_acquire) - r);
    if (n == 0) return 0;
    read_.store(r + n, std::memory_order_release);
    return n;
}

bool Stream::seek_mixer(int64_t frame) {
    if (!opened() || !mixer_decodable_ || !decoder_ || error_.load()) return false;
    const int64_t len = clip_->length();
    if (len <= 0) return false;
    if (frame < 0) frame = 0;
    if (frame >= len) {
        if (!loop.load(std::memory_order_relaxed)) {
            read_.store(write_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            position_ = len;
            finished_.store(true, std::memory_order_release);
            return true;
        }
        frame %= len;
    }
    if (!decoder_->seek(frame)) {
        error_.store(true);
        finished_.store(true, std::memory_order_release);
        return false;
    }
    read_.store(0, std::memory_order_relaxed);
    write_.store(0, std::memory_order_relaxed);
    position_ = frame;
    finished_.store(false, std::memory_order_release);
    return true;
}

bool Stream::drained() const {
    const int st = state_.load(std::memory_order_acquire);
    if (st == kFailed) return true;
    if (st != kOpened) return false;  // kUnopened or kReseeking: prefill not published yet
    return finished_.load(std::memory_order_acquire) && (error_.load() || !loop.load()) && available() == 0;
}

Source::Source() : shared(std::make_shared<SourceShared>()) {}

// --- Voices and commands --------------------------------------------------------------------------

namespace {
constexpr int kChunk = 256;  // frames a voice takes from its stream at a time
constexpr int kRampFrames = 64;  // volume changes ramp over this many frames

// Vectorized stereo buffer and 1:1 mixing kernels (ARMv7 NEON on PS Vita; auto-vectorizable scalar elsewhere).
inline void add_buffer(float* __restrict dst, const float* __restrict src, int count) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    int i = 0;
    for (; i + 8 <= count; i += 8) {
        vst1q_f32(dst + i, vaddq_f32(vld1q_f32(dst + i), vld1q_f32(src + i)));
        vst1q_f32(dst + i + 4, vaddq_f32(vld1q_f32(dst + i + 4), vld1q_f32(src + i + 4)));
    }
    for (; i + 4 <= count; i += 4) {
        vst1q_f32(dst + i, vaddq_f32(vld1q_f32(dst + i), vld1q_f32(src + i)));
    }
    for (; i < count; i++) dst[i] += src[i];
#else
    for (int i = 0; i < count; i++) dst[i] += src[i];
#endif
}

inline void scale_buffer(float* __restrict buf, int count, float gain) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    int i = 0;
    for (; i + 8 <= count; i += 8) {
        vst1q_f32(buf + i, vmulq_n_f32(vld1q_f32(buf + i), gain));
        vst1q_f32(buf + i + 4, vmulq_n_f32(vld1q_f32(buf + i + 4), gain));
    }
    for (; i + 4 <= count; i += 4) {
        vst1q_f32(buf + i, vmulq_n_f32(vld1q_f32(buf + i), gain));
    }
    for (; i < count; i++) buf[i] *= gain;
#else
    for (int i = 0; i < count; i++) buf[i] *= gain;
#endif
}

inline void mix_scaled_buffer(float* __restrict dst, const float* __restrict src, int count, float gain) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    int i = 0;
    for (; i + 8 <= count; i += 8) {
        vst1q_f32(dst + i, vmlaq_n_f32(vld1q_f32(dst + i), vld1q_f32(src + i), gain));
        vst1q_f32(dst + i + 4, vmlaq_n_f32(vld1q_f32(dst + i + 4), vld1q_f32(src + i + 4), gain));
    }
    for (; i + 4 <= count; i += 4) {
        vst1q_f32(dst + i, vmlaq_n_f32(vld1q_f32(dst + i), vld1q_f32(src + i), gain));
    }
    for (; i < count; i++) dst[i] += src[i] * gain;
#else
    for (int i = 0; i < count; i++) dst[i] += src[i] * gain;
#endif
}

inline void scale_stereo_ramped(float* buf, int frames, float from, float to) {
    if (from == to) {
        scale_buffer(buf, frames * 2, to);
        return;
    }
    const int ramp_end = std::min(frames, kRampFrames);
    for (int i = 0; i < ramp_end; i++) {
        const float g = from + (to - from) * (float(i + 1) / float(kRampFrames));
        buf[2 * i] *= g;
        buf[2 * i + 1] *= g;
    }
    if (ramp_end < frames) scale_buffer(buf + 2 * ramp_end, (frames - ramp_end) * 2, to);
}

inline void mix_stereo_ramped(float* dst, const float* src, int frames, float from, float to) {
    if (from == to) {
        if (to == 1.0f) add_buffer(dst, src, frames * 2);
        else mix_scaled_buffer(dst, src, frames * 2, to);
        return;
    }
    const int ramp_end = std::min(frames, kRampFrames);
    for (int i = 0; i < ramp_end; i++) {
        const float g = from + (to - from) * (float(i + 1) / float(kRampFrames));
        dst[2 * i] += src[2 * i] * g;
        dst[2 * i + 1] += src[2 * i + 1] * g;
    }
    if (ramp_end < frames) {
        if (to == 1.0f) add_buffer(dst + 2 * ramp_end, src + 2 * ramp_end, (frames - ramp_end) * 2);
        else mix_scaled_buffer(dst + 2 * ramp_end, src + 2 * ramp_end, (frames - ramp_end) * 2, to);
    }
}

constexpr float kMaxGain = 1024.0f;  // +60 dB: far above any real gain, keeps ramps and sums finite
constexpr double kMaxPreMasterGain = 1e18;  // keeps intermediate voice mix finite before master_ scales it down
inline float sanitize_nonneg(float v) { return (std::isfinite(v) && v > 0.0f) ? v : 0.0f; }
inline float sanitize_gain(float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, kMaxGain) : 0.0f; }
// Combines source volume and one-shot scale without clamping scale on its own, clamping only the
// final combined gain (volume * scale * listener) to kMaxGain while keeping intermediate samples
// finite. Bit-identical to `volume * scale` for normal gains.
inline float combine_voice_gain(float volume, float scale, float listener_max) {
    const float v = sanitize_nonneg(volume);
    const float s = sanitize_nonneg(scale);
    if (v == 0.0f || s == 0.0f) return 0.0f;
    const double lm = double(sanitize_gain(listener_max));
    const double cap = lm > 0.0 ? std::min(double(kMaxGain) / lm, kMaxPreMasterGain) : double(kMaxGain);
    const double prod = double(v) * double(s);
    if (prod > cap) return float(cap);
    if (v <= kMaxGain && s <= kMaxGain) return v * s;
    return float(prod);
}

std::atomic<bool> g_fail_streamer_start_for_tests{false};
std::atomic<bool> g_fail_loader_start_for_tests{false};

}  // namespace

void Mixer::set_fail_worker_starts_for_tests(bool fail_streamer, bool fail_loader) {
    g_fail_streamer_start_for_tests.store(fail_streamer, std::memory_order_release);
    g_fail_loader_start_for_tests.store(fail_loader, std::memory_order_release);
}

namespace {
// Unity 2020 AudioRenderer tone sweeps: a fourth-order Butterworth low-pass (resonance
// multiplies both pole pairs' Q) and a second-order high-pass. Work at the output rate.
struct VoiceFilters {
    SourceFilters params;
    samples::FilterStage low1, low2, high;
    std::optional<ThreeBandEq> eq;

    void configure(const SourceFilters& p, int rate) {
        if (!(p.eq == params.eq)) {
            if (p.eq.low_hz) eq.emplace(p.eq, rate);
            else eq.reset();
        }
        auto tangent = [rate](float hz) {
            return std::tan(3.14159265f * std::min(hz / float(rate), 0.499f));
        };
        if (p.low_hz != params.low_hz || p.low_q != params.low_q) {
            if (p.low_hz > 0) {
                const float g = tangent(p.low_hz);
                low1.tune(g, 0.5411961f * p.low_q);
                low2.tune(g, 1.3065630f * p.low_q);
            } else {
                low1 = low2 = {};
            }
        }
        if (p.high_hz != params.high_hz || p.high_q != params.high_q) {
            if (p.high_hz > 0) high.tune(tangent(p.high_hz), p.high_q);
            else high = {};
        }
        params = p;
    }

    void process(float& l, float& r, bool after = false) {
        if (!after && eq) eq->process(l, r);
        if (params.low_hz && params.low_after == after) {
            low1.process(l, r, false);
            low2.process(l, r, false);
        }
        if (params.high_hz && params.high_after == after) {
            high.process(l, r, true);
        }
    }
};

using samples::StereoGains;

StereoGains pan_gains(float pan, SpatialPan spatial, bool mono) {
    pan = std::isnan(pan) ? 0.0f : std::clamp(pan, -1.0f, 1.0f);
    const float l = pan > 0 ? 1 - pan : 1, r = pan < 0 ? 1 + pan : 1;
    const float wet = spatial.blend, dry = 1 - wet;
    if (wet == 0) return {l, 0, 0, r};  // retain the original 2D path, including mono gain

    // Unity 2020 AudioRenderer: for each input at lateral direction x, R - L = x
    // and L^2 + R^2 = 1. Spread moves the two inputs independently, even behind us.
    auto left_gain = [](float x) { return 0.5f * (std::sqrt(2 - x * x) - x); };
    const float x = std::clamp(spatial.left, -1.0f, 1.0f);
    const float y = std::clamp(spatial.right, -1.0f, 1.0f);
    const float ll = left_gain(x), lr = left_gain(y);
    const float rl = ll + x, rr = lr + y;
    if (mono) {
        // At nonzero spread Unity treats mono as two half-amplitude inputs for
        // both paths. With no spread its dry path uses equal-power mono pan.
        const float dl = spatial.spread ? l * 0.5f : std::sqrt(0.5f * (1 - pan));
        const float dr = spatial.spread ? r * 0.5f : std::sqrt(0.5f * (1 + pan));
        return {dry * dl + wet * 0.5f * (ll + lr), 0, 0, dry * dr + wet * 0.5f * (rl + rr)};
    }
    return {dry * l + wet * ll, wet * lr, wet * rl, dry * r + wet * rr};
}
}  // namespace

struct Mixer::Voice {
    std::shared_ptr<SourceShared> src;
    uint32_t serial = 0;
    uint32_t seek = 0;  // the source's seek this voice's stream is of
    uint64_t seq = 0;   // monotonic arrival sequence: breaks priority/audibility ties
    bool oneshot = false;
    std::shared_ptr<Stream> stream;
    int64_t length = 0;
    int channels = 2;
    int clip_rate = 44100;
    double start_at = -1;  // output frame where first_frame plays (fractional); <0: as soon as possible
    int64_t end_at = INT64_MAX;
    bool started = false, paused = false, ignore_listener_pause = false, done = false;
    float volume = 1, scale = 1, pitch = 1;
    StereoGains pan{1, 0, 0, 1};
    VoiceFilters filters;
    float zone_send = 0;
    size_t next_distorted = 0;
    bool mute = false;
    bool sort_loop = false;  // mixer-thread snapshot of stream->loop for race-free strict weak ordering in voice_better
    int priority = 128;
    int bus_id = 0;
    float bus_input_scale = 1.0f;
    // Output gains, ramped toward the target.
    StereoGains gains{};
    bool gains_set = false;
    // Resampler: cur/next are clip frames cur_index and the one after it, frac between them.
    uint32_t frac = 0;
    float cur[2] = {0, 0}, next[2] = {0, 0};
    int64_t cur_index = 0;
    int64_t first_frame = 0;  // where the stream starts
    double due = 0;           // the output frame it was asked to start at: the clock at its Play, or its schedule
    double paused_at = -1.0;  // DSP clock when paused before start (so paused duration is excluded from catch-up)
    double catch_up_frac = 0; // sub-sample fractional phase from late-open cursor catch-up
    bool scheduled = false;   // PlayScheduled / PlayDelayed explicit DSP anchor
    bool waited_for_open = false;  // observed !st.opened() on at least one DSP block
    bool suppress_catch_up = false;  // explicit SetStream seek before start: play from sought frame without catch-up
    bool primed = false, next_wrapped = false, mixer_fills = false, resync_stream = false, resync_pending = false;
    int64_t last_resync_dsp = -1;  // block that accepted the worker's virtual-to-real reseek
    size_t resync_available = 0;
    bool started_silent = false;  // started with mute or zero volume: virtualize immediately without decoding
    uint8_t silent_blocks = 0;    // consecutive steady zero-gain blocks while audible
    static constexpr uint8_t kSilentVirtualBlocks = 4;  // ~85 ms grace before virtualizing muted worker streams
    uint8_t resync_retries = 0;  // bounds fresh catch-up reseeks per promotion on persistently slow storage
    static constexpr uint8_t kMaxResyncRetries = 1;
    uint32_t record = 0;      // its StartRecord's index + 1 (0: none)
    // A wrapped first frame set aside when the loop was turned off at the boundary, in case it
    // is turned on again before the end.
    float held[2] = {0, 0};
    bool held_valid = false;
    // Frames the cursor moved past while the stream had none (an underrun): the voice keeps time
    // with the DSP clock, plays silence for them, and drops them when they arrive.
    int64_t missing = 0;
    // Two stereo frames of prefix let a bulk run prepend cur/next across a refill.
    float chunk[4 + kChunk * kMaxChannels];
    int chunk_pos = 0, chunk_len = 0;
    Voice* next_dead = nullptr;  // intrusive link for dead_ and graveyard_

    inline void refill_chunk() {
        if (missing > 0) missing -= int64_t(stream->skip(size_t(missing)));
        chunk_len = missing > 0 ? 0 : int(stream->read(chunk + 4, kChunk));
        chunk_pos = 0;
        // High pitch or a high clip rate can consume more than a full ring in one DSP block.
        // Only the decoder's owner may refill here. Worker streams still keep time through stalls.
        if (!chunk_len && mixer_fills && stream->fill()) chunk_len = int(stream->read(chunk + 4, kChunk));
    }
    inline bool pull(float out[2], bool& ring_dry) {
        if (chunk_pos == chunk_len) {
            if (ring_dry) {
                out[0] = out[1] = 0;
                missing++;
                return false;
            }
            refill_chunk();
            if (chunk_len == 0) {
                out[0] = out[1] = 0;
                missing++;
                if (!mixer_fills) ring_dry = true;
                return false;
            }
        }
        const float* f = &chunk[4 + chunk_pos++ * channels];
        // ITU-R BS.775 downmix to stereo from SMPTE/WAVE channel order (FL, FR, C, LFE, RL, RR, SL, SR).
        constexpr float kInvSqrt2 = 0.7071067811865475f;
        switch (channels) {
            case 1:
                out[0] = f[0];
                out[1] = f[0];
                break;
            case 2:
                out[0] = f[0];
                out[1] = f[1];
                break;
            case 3:  // FL, FR, C
                out[0] = f[0] + kInvSqrt2 * f[2];
                out[1] = f[1] + kInvSqrt2 * f[2];
                break;
            case 4:  // FL, FR, RL, RR
                out[0] = f[0] + kInvSqrt2 * f[2];
                out[1] = f[1] + kInvSqrt2 * f[3];
                break;
            case 5:  // FL, FR, C, RL, RR
                out[0] = f[0] + kInvSqrt2 * (f[2] + f[3]);
                out[1] = f[1] + kInvSqrt2 * (f[2] + f[4]);
                break;
            case 6:  // FL, FR, C, LFE, RL, RR (ITU-R BS.775 omits LFE)
                out[0] = f[0] + kInvSqrt2 * (f[2] + f[4]);
                out[1] = f[1] + kInvSqrt2 * (f[2] + f[5]);
                break;
            case 7:  // FL, FR, C, LFE, RC, SL, SR (ITU-R BS.775 omits LFE)
                out[0] = f[0] + kInvSqrt2 * (f[2] + f[4] + f[5]);
                out[1] = f[1] + kInvSqrt2 * (f[2] + f[4] + f[6]);
                break;
            case 8:  // FL, FR, C, LFE, RL, RR, SL, SR (ITU-R BS.775 omits LFE)
                out[0] = f[0] + kInvSqrt2 * (f[2] + f[4] + f[6]);
                out[1] = f[1] + kInvSqrt2 * (f[2] + f[5] + f[7]);
                break;
            default:
                out[0] = f[0];
                out[1] = channels >= 2 ? f[1] : f[0];
                break;
        }
        return true;
    }
    inline bool pull(float out[2]) {
        bool dry = false;
        return pull(out, dry);
    }
    inline bool advance(bool loop_now, bool& ring_dry) {
        cur[0] = next[0];
        cur[1] = next[1];
        cur_index++;
        if (cur_index >= length) {
            // The loop flag decides now, when the wrap is consumed, not when it was prefetched.
            if (!loop_now) return false;
            if (!next_wrapped) {
                // Turned on at the boundary: wrap here, with the set-aside first frame if there is one.
                if (held_valid) {
                    cur[0] = held[0];
                    cur[1] = held[1];
                    held_valid = false;
                } else {
                    pull(cur, ring_dry);
                }
            }
            cur_index = 0;
        }
        next_wrapped = false;
        if (cur_index + 1 < length) {
            pull(next, ring_dry);
        } else if (loop_now) {
            next_wrapped = true;
            pull(next, ring_dry);
        } else {
            next[0] = next[1] = 0;
        }
        return true;
    }
    inline bool advance(bool loop_now) {
        bool dry = false;
        return advance(loop_now, dry);
    }
    // O(1) cursor and missing-frame advance across `adv` clip frames when the stream ring is dry
    // and cur/next are already silent (no held boundary frame). Exact match to calling advance() `adv` times.
    bool advance_underrun_fast(uint64_t adv, bool loop_now) {
        if (adv == 0) return true;
        const int64_t len = length;
        if (!loop_now) {
            if (len <= 0 || cur_index >= len) {
                cur_index = len;
                return false;
            }
            const uint64_t steps_to_end = uint64_t(len - cur_index);
            if (adv >= steps_to_end) {
                const int64_t last_pull = len - 2;
                if (last_pull > cur_index) missing += last_pull - cur_index;
                cur_index = len;
                next_wrapped = false;
                return false;
            }
            const int64_t next_idx = cur_index + int64_t(adv);
            const int64_t pull_hi = std::min<int64_t>(next_idx, len - 2);
            if (pull_hi > cur_index) missing += pull_hi - cur_index;
            cur_index = next_idx;
            next_wrapped = false;
            return true;
        }
        if (len <= 0) {
            cur_index = 0;
            next_wrapped = true;
            missing += int64_t(adv);
            return true;
        }
        const bool boundary_extra = (cur_index + 1 >= len) && !next_wrapped;
        missing += int64_t(adv) + (boundary_extra ? 1 : 0);
        uint64_t pos;
        if (cur_index < 0) {
            pos = (adv - 1) % uint64_t(len);
        } else {
            pos = (uint64_t(cur_index) % uint64_t(len) + (adv % uint64_t(len))) % uint64_t(len);
        }
        cur_index = int64_t(pos);
        next_wrapped = (cur_index + 1 >= len);
        return true;
    }
    size_t buffered() const {
        const int64_t have = int64_t(chunk_len - chunk_pos) + int64_t(stream->available()) - missing;
        return size_t(std::max<int64_t>(0, have));
    }
    // Unity's virtualisation order within a priority: the loudest first. Muted or pitch-paused counts as silent.
    float audibility(float listener_max) const {
        if (mute || !std::isfinite(pitch) || pitch <= 0.0f) return 0.0f;
        // Panning redistributes the voice without changing its priority.
        return combine_voice_gain(volume, scale, listener_max);
    }
    void reset_stream(std::shared_ptr<Stream> s, int64_t frame) {
        if (stream && stream != s) stream->released.store(true);  // mixer thread: nothing reads the old one now
        stream = std::move(s);
        chunk_pos = chunk_len = 0;
        missing = 0;
        held_valid = false;
        primed = false;
        resync_stream = false;
        resync_pending = false;
        resync_retries = 0;
        last_resync_dsp = -1;
        resync_available = 0;
        silent_blocks = 0;
        waited_for_open = false;
        catch_up_frac = 0.0;
        frac = 0;
        first_frame = frame;
        cur_index = frame;
    }
};

constexpr int kCompSubBlock = 32;         // 0.67 ms at 48 kHz: sub-block size for steady-state / slow attacks
constexpr int kCompFastAttackMax = 128;   // 2.67 ms at 48 kHz: run per-sample on rising attack transients

struct Mixer::BusEffectState {
    BusEffect::Kind kind = BusEffect::Kind::Compressor;
    bool linked = true;
    bool use_sidechain = false;
    bool fast_attack = false;
    bool initialized = false;
    int sidechain_bus = 0;
    // Precomputed linear/exponential DSP constants.
    float thresh_lin = 1.0f;
    float inv_thresh_lin = 1.0f;
    float slope = 0.0f;            // 1/ratio - 1 (<= 0)
    float makeup_lin = 1.0f;       // Compressor makeup OR Limiter maximizer gain
    float ceiling_lin = 1.0f;      // Limiter ceiling
    float distortion = 0.0f;
    float atk_coeff = 0.0f;        // Compressor sub-block attack coeff
    float rel_coeff = 0.0f;        // Compressor sub-block OR Limiter per-sample release coeff
    float atk_sample_coeff = 0.0f; // Compressor per-sample attack coeff (fast attack transients)
    float rel_sample_coeff = 0.0f; // Compressor per-sample release coeff
    float block_rel_coeff = 0.0f;
    // Persistent envelope & smoothed gain state.
    float env_l = 0.0f, env_r = 0.0f;
    float cur_gain_l = 1.0f, cur_gain_r = 1.0f;
    // Reverb: its state, made on the main thread (add_bus_effect) and handed over in the command; a replaced one
    // goes back in the command, so it is freed on the main thread too. ~Mixer frees the last ones.
    Reverb* reverb = nullptr;

    void configure(const BusEffect& fx, int rate, int block, bool preserve_state) {
        const bool keep = preserve_state && initialized && kind == fx.kind;
        kind = fx.kind;
        linked = fx.linked;
        use_sidechain = fx.use_sidechain;
        sidechain_bus = (fx.sidechain_bus > 0 && fx.sidechain_bus < kMaxBuses) ? fx.sidechain_bus : 0;
        const float safe_rate = rate > 0 ? float(rate) : 48000.0f;
        const float safe_block = block > 0 ? float(block) : 1024.0f;
        if (kind == BusEffect::Kind::Compressor) {
            const float thresh_db = std::isfinite(fx.threshold_db) ? std::clamp(fx.threshold_db, -60.0f, 0.0f) : 0.0f;
            const float ratio = std::isfinite(fx.ratio) ? std::clamp(fx.ratio, 1.0f, 50.0f) : 1.0f;
            const float atk_ms = std::isfinite(fx.attack_ms) ? std::clamp(fx.attack_ms, 0.01f, 500.0f) : 20.0f;
            const float rel_ms = std::isfinite(fx.release_ms) ? std::clamp(fx.release_ms, 10.0f, 5000.0f) : 100.0f;
            const float makeup_db = std::isfinite(fx.makeup_db) ? std::clamp(fx.makeup_db, -30.0f, 30.0f) : 0.0f;
            thresh_lin = std::pow(10.0f, thresh_db * 0.05f);
            inv_thresh_lin = thresh_lin > 0.0f ? (1.0f / thresh_lin) : 1.0f;
            slope = (1.0f / ratio) - 1.0f;
            makeup_lin = std::pow(10.0f, makeup_db * 0.05f);
            ceiling_lin = 1.0f;
            // FMOD attack reaches 90% in attack_ms (exp(-ln(10) * t / attack_s)); release uses exp(-t / release_s).
            constexpr float kLn10 = 2.302585093f;
            const float atk_samples = atk_ms * 0.001f * safe_rate;
            const float rel_samples = rel_ms * 0.001f * safe_rate;
            fast_attack = atk_samples <= float(kCompFastAttackMax);
            atk_coeff = std::exp(-kLn10 * float(kCompSubBlock) / atk_samples);
            rel_coeff = std::exp(-float(kCompSubBlock) / rel_samples);
            atk_sample_coeff = std::exp(-kLn10 / atk_samples);
            rel_sample_coeff = std::exp(-1.0f / rel_samples);
            block_rel_coeff = std::exp(-safe_block / rel_samples);
            if (!keep) {
                env_l = env_r = 0.0f;
                cur_gain_l = cur_gain_r = makeup_lin;
            }
        } else if (kind == BusEffect::Kind::Distortion) {
            distortion = std::isfinite(fx.distortion) ? std::clamp(fx.distortion, 0.0f, 0.9999f) : 0.0f;
        } else if (kind == BusEffect::Kind::Reverb) {
            if (reverb) {
                reverb->configure(fx.reverb);
                if (!keep) reverb->clear();
            }
        } else {
            const float rel_ms = std::isfinite(fx.release_ms) ? std::clamp(fx.release_ms, 1.0f, 1000.0f) : 10.0f;
            const float ceil_db = std::isfinite(fx.ceiling_db) ? std::clamp(fx.ceiling_db, -12.0f, 0.0f) : 0.0f;
            const float max_db = std::isfinite(fx.makeup_db) ? std::clamp(fx.makeup_db, 0.0f, 12.0f) : 0.0f;
            ceiling_lin = std::pow(10.0f, ceil_db * 0.05f);
            makeup_lin = std::pow(10.0f, max_db * 0.05f);
            thresh_lin = ceiling_lin;
            inv_thresh_lin = 1.0f;
            slope = 0.0f;
            fast_attack = false;
            atk_coeff = 0.0f;
            atk_sample_coeff = 0.0f;
            rel_coeff = std::exp(-1.0f / (rel_ms * 0.001f * safe_rate));
            rel_sample_coeff = rel_coeff;
            block_rel_coeff = std::exp(-safe_block / (rel_ms * 0.001f * safe_rate));
            if (keep) {
                if (env_l < ceiling_lin) env_l = ceiling_lin;
                if (env_r < ceiling_lin) env_r = ceiling_lin;
            } else {
                env_l = env_r = ceiling_lin;
                cur_gain_l = cur_gain_r = makeup_lin;
            }
        }
        initialized = true;
    }
};

struct Mixer::BusTap {
    static constexpr uint32_t kFftSize = kBusTapFrames;
    // Quadruple-sized ring (2048 floats = 8 KiB) guarantees that while the reader copies
    // [w1 - 512, w1) and verifies (w2 - w1) <= (kRingSize - 2 * kFftSize) == 1024, even an
    // uncommitted in-progress mixer write [w2, w2 + 512) is strictly disjoint from [w1 - 512, w1).
    static constexpr uint32_t kRingSize = kFftSize * 4;
    static constexpr uint32_t kRingMask = kRingSize - 1;
    static_assert((kFftSize & (kFftSize - 1)) == 0, "kFftSize must be a power of two");
    static_assert((kRingSize & (kRingSize - 1)) == 0, "kRingSize must be a power of two");
    static_assert(std::atomic<uint32_t>::is_always_lock_free, "BusTap requires lock-free 32-bit atomics");

    std::atomic<bool> enabled{false};
    std::atomic<uint32_t> write_pos{0};
    uint32_t silent_frames = kFftSize;  // mixer-thread-only: skips redundant zero-fills while bus stays quiet
    std::atomic<uint32_t> samples[kRingSize]{};

    static inline uint32_t float_to_bits(float v) noexcept {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        return bits;
    }

    static inline float bits_to_float(uint32_t bits) noexcept {
        float v = 0.0f;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    }

    // Mixer thread only: zero locks, zero heap allocations.
    void write_audio(const float* stereo, int n, float from_gain, float to_gain, bool fresh_enable, bool input) noexcept {
        if (n <= 0) return;
        const int start = n > int(kFftSize) ? (n - int(kFftSize)) : 0;
        const int count = n - start;
        uint32_t w = write_pos.load(std::memory_order_relaxed);
        if (fresh_enable && count < int(kFftSize)) {
            const uint32_t pad = kFftSize - uint32_t(count);
            for (uint32_t i = 0; i < pad; i++) samples[(w + i) & kRingMask].store(0u, std::memory_order_relaxed);
            w += pad;
        }
        const bool flat = (from_gain == to_gain);
        for (int i = start; i < n; i++) {
            const float g =
                flat ? to_gain
                     : (i < kRampFrames ? from_gain + (to_gain - from_gain) * (float(i + 1) / float(kRampFrames))
                                        : to_gain);
            const float mono = input ? stereo[2 * i] : 0.5f * (stereo[2 * i] + stereo[2 * i + 1]) * g;
            samples[w & kRingMask].store(float_to_bits(std::isfinite(mono) ? mono : 0.0f), std::memory_order_relaxed);
            w++;
        }
        silent_frames = 0;
        write_pos.store(w, std::memory_order_release);
    }

    // Mixer thread only: flushes stale samples with silence when a tapped bus goes quiet.
    void write_silence(int n, bool fresh_enable) noexcept {
        if (n <= 0) return;
        if (fresh_enable) silent_frames = 0;
        if (silent_frames >= kFftSize) return;
        const uint32_t count = fresh_enable ? kFftSize : std::min<uint32_t>(uint32_t(n), kFftSize - silent_frames);
        const uint32_t w = write_pos.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < count; i++) samples[(w + i) & kRingMask].store(0u, std::memory_order_relaxed);
        silent_frames += count;
        write_pos.store(w + count, std::memory_order_release);
    }
};

struct Mixer::Bus {
    bool configured = false;
    int parent = 0;
    float gain = 1.0f, target_gain = 1.0f;
    float post_gain = 1.0f, target_post_gain = 1.0f;
    float pitch = 1.0f;  // set_bus_pitch
    bool gains_set = false;
    bool preserve_effect_state = false;
    float* buf = nullptr;  // stereo float[block * 2], allocated on main thread, freed in ~Mixer
    struct Tap {
        std::unique_ptr<BusTap> storage;  // main thread only, retained until mixer teardown
        std::atomic<BusTap*> published{nullptr};
        bool was_enabled = false;  // mixer thread only

        void write(const float* samples, int n, bool input, float from = 1.0f, float to = 1.0f) {
            BusTap* tap = published.load(std::memory_order_acquire);
            if (!tap) return;
            const bool fresh = !was_enabled;
            was_enabled = tap->enabled.load(std::memory_order_acquire);
            if (!was_enabled) return;
            if (!samples || (from == 0.0f && to == 0.0f)) tap->write_silence(n, fresh);
            else tap->write_audio(samples, n, from, to, fresh, input);
        }
    };
    Tap input_tap, output_tap;
    int effect_count = 0;
    BusEffectState effects[kMaxBusEffects];
    // Sends (set_bus_send): after the effects, the bus's signal times the gain into the target bus.
    int send_count = 0;
    int send_to[kMaxBusSends] = {};
    float send_gain[kMaxBusSends] = {}, send_target_gain[kMaxBusSends] = {};
};

// Move the staged edit itself through the queue. Frequent voice commands
// neither construct nor copy an entire bus chain, and collect owns disposal.
struct Mixer::EffectEdit {
    bool reset_state = true;
    // BusEffects: a bus's effect chain edit as one command (clear_bus_effects and the add_bus_effect calls after it), so
    // the mixer never mixes a block between the clear and the adds.
    bool clears = false;
    int effect_count = 0;
    BusEffect effects[kMaxBusEffects]{};
    std::unique_ptr<Reverb> reverbs[kMaxBusEffects];  // made on the main thread; replaced ones come back in them
    std::unique_ptr<float[]> bus_buf;
};

struct Mixer::Command {
    enum Type {
        Play,
        OneShot,
        Stop,
        StopClip,
        Params,
        Pause,
        SetStream,
        ScheduleStart,
        ScheduleEnd,
        Listener,
        Zone,
        BusSet,
        BusEffects,
        SetSourceBus,
        BusPitch,
        BusSend,
    } type;
    explicit Command(Type t) : type(t) {}
    std::shared_ptr<SourceShared> src;
    uint32_t serial = 0;
    Voice* voice = nullptr;  // Play, OneShot: built on the main thread
    std::shared_ptr<Stream> stream;
    std::weak_ptr<const ClipAudio> weak_clip;  // StopClip: matched via owner_before; does not retain ClipAudio
    int64_t frame = 0;  // SetStream: clip frame
    uint32_t seek = 0;  // SetStream: the source's seek
    double at = -1;     // DSP frame (fractional for scheduled starts)
    float volume = 1, pitch = 1, pan = 0;
    SpatialPan spatial_pan;
    SourceFilters filters;
    float zone_send = 0;
    bool mute = false, stop_one_shots = true, ignore_listener_pause = false, paused = false;
    int priority = 128;
    int bus_id = 0, parent_bus_id = 0;
    float bus_gain = 1.0f, bus_post_gain = 1.0f, bus_input_scale = 1.0f;
    std::unique_ptr<EffectEdit> edit;
    std::optional<ReverbParams> zone_params;
    std::unique_ptr<Reverb> zone;
    std::unique_ptr<float[]> bus_buf;  // transferred to Bus::buf on mixer thread; spare freed on main thread
};

struct Mixer::CommandBatch {
    std::vector<Command> cmds;
    CommandBatch* next = nullptr;
};

// --- Mixer ----------------------------------------------------------------------------------------

Mixer::Mixer(const MixerConfig& config) : config_(config) {
    if (config_.trace_underruns) underrun_records_.reserve(kMaxUnderrunRecords);
    ring_pool_ = std::make_shared<RingBufferPool>();
    streams_.reserve(64);
    batch_cmds_.reserve(256);
    collect_reports_scratch_.reserve(16);
    collect_dead_scratch_.reserve(32);
    std::fill(std::begin(bus_pitch_shadow_), std::end(bus_pitch_shadow_), 1.0f);
    if (config_.block <= 0) config_.block = 1024;
    if (config_.virtual_voices < 0) config_.virtual_voices = 0;
    voice_cap_ = size_t(config_.virtual_voices);
    if (voice_cap_ > 0) {
        voices_ = std::make_unique<Voice*[]>(voice_cap_);
        order_ = std::make_unique<Voice*[]>(voice_cap_);
    }
    for (int i = 0; i < 2; i++) {
        auto* b = new CommandBatch();
        b->cmds.reserve(256);
        b->next = free_batches_;
        free_batches_ = b;
        free_batch_count_++;
    }
    block_buf_.assign(size_t(config_.block) * 2, 0.0f);
    distortion_buf_.resize(block_buf_.size());
    block_used_ = config_.block;
    buses_ = std::make_unique<Bus[]>(kMaxBuses);
    limiter_release_coeff_ = config_.rate > 0 ? std::exp(-1.0f / (0.100f * float(config_.rate))) : 0.0f;
    if (!config_.frame_driven &&
        (g_fail_streamer_start_for_tests.load(std::memory_order_acquire) ||
         !streamer_.start("radical_audio_stream", [this] { streamer_main(); },
                          platform::NativeThread::kDefaultStack, kAudioStreamThread.priority,
                          kAudioStreamThread.affinity))) {
        // No thread for the streamer: render() fills the streams itself, as in a frame-driven run.
        RWARN("audio", "no streamer thread: streams are decoded by the mixer as it renders");
        config_.frame_driven = true;
    }
    if (!config_.frame_driven) {
        // Low priority on Core 2 (equal to radical_audio_stream and radical_audio_mem, isolated from
        // Core 0 main and Core 1 Realtime radical_audio_out): prevents Realtime audio output from
        // preempting a worker holding newlib's global non-PI __malloc_lock, and equal priority with
        // cooperative yields prevents multi-chunk decode_once or decode bursts from starving peers.
        loader_running_ =
            !g_fail_loader_start_for_tests.load(std::memory_order_acquire) &&
            loader_.start("radical_audio_load", [this] { loader_main(); },
                          platform::NativeThread::kDefaultStack, kAudioLoadThread.priority,
                          kAudioLoadThread.affinity);
        if (!loader_running_) RWARN("audio", "no loader thread: the streamer reads clips itself");
    }
}

bool Mixer::ensure_mem_worker() {
    if (config_.frame_driven) return false;
    if (mem_running_.load(std::memory_order_acquire)) return true;
    std::lock_guard<platform::Mutex> lock(mem_start_mutex_);
    if (quit_.load() || mem_running_.load(std::memory_order_relaxed))
        return mem_running_.load(std::memory_order_relaxed);
    auto warn_once = [&] {
        if (!mem_start_warned_) {
            mem_start_warned_ = true;
            AUDIO_LOG(Warn, "no in-memory decode thread: in-memory compressed streams fall back to the streamer");
        }
    };
    int fail_left = fail_mem_worker_starts_.load();
    while (fail_left > 0) {
        if (fail_mem_worker_starts_.compare_exchange_weak(fail_left, fail_left - 1)) {
            warn_once();
            return false;
        }
    }
    if (mem_worker_.start("radical_audio_mem", [this] { mem_worker_main(); },
                          platform::NativeThread::kDefaultStack, kAudioMemThread.priority,
                          kAudioMemThread.affinity)) {
        mem_running_.store(true, std::memory_order_release);
        return true;
    }
    warn_once();
    return false;
}

void Mixer::stop_workers() {
    {
        std::lock_guard<platform::Mutex> lock(prewarm_mutex_);
        for (auto& e : prewarmed_) {
            if (e.stream) {
                e.stream->cancelled.store(true, std::memory_order_release);
                e.stream->released.store(true, std::memory_order_release);
            }
        }
        prewarmed_.clear();
    }
    {
        std::lock_guard<platform::Mutex> lock(mem_start_mutex_);
        quit_.store(true);
    }
    // A notify made before a worker waits is kept, so none can miss this one.
    load_wake_.notify();
    streamer_wake_.notify();
    mem_wake_.notify();
    loader_.join();
    streamer_.join();
    mem_worker_.join();
    std::vector<std::shared_ptr<const ClipAudio>> pending_upgrades;
    std::vector<std::weak_ptr<const ClipAudio>> pending_decodes;
    {
        std::lock_guard<platform::Mutex> lock(load_mutex_);
        pending_upgrades.swap(upgrade_queue_);
        pending_decodes.swap(decode_queue_);
        vorbis_prewarm_queue_.clear();
    }
    for (const auto& clip : pending_upgrades) clip->release_upgrade_claim();
    for (const auto& w : pending_decodes) {
        if (auto clip = w.lock()) clip->release_decode_claim();
    }
}

Mixer::~Mixer() {
    stop_workers();
    for (size_t i = 0; i < voice_count_; i++) delete voices_[i];
    auto delete_voices = [](Voice* head) {
        while (head) {
            Voice* next = head->next_dead;
            delete head;
            head = next;
        }
    };
    delete_voices(dead_head_);
    delete_voices(graveyard_head_);
    if (pending_) {
        for (Command& c : pending_->cmds) delete c.voice;
        delete pending_;
    }
    auto delete_batches = [](CommandBatch* head) {
        while (head) {
            CommandBatch* next = head->next;
            delete head;
            head = next;
        }
    };
    delete_batches(done_head_);
    delete_batches(retired_head_);
    delete_batches(free_batches_);
    if (buses_) {
        for (int i = 0; i < kMaxBuses; i++) {
            delete[] buses_[i].buf;
            for (BusEffectState& fx : buses_[i].effects) delete fx.reverb;
        }
    }
    collect_reports_scratch_.clear();
    collect_dead_scratch_.clear();
    streams_.clear();
    if (ring_pool_) ring_pool_->clear();
}

void Mixer::begin_batch() { ++batch_depth_; }

void Mixer::end_batch() {
    if (batch_depth_ <= 0) return;
    if (--batch_depth_ > 0 || batch_cmds_.empty()) return;
    std::lock_guard<platform::Mutex> lock(queue_mutex_);
    if (!pending_) {
        if (free_batches_) {
            pending_ = free_batches_;
            free_batches_ = free_batches_->next;
            pending_->next = nullptr;
            free_batch_count_--;
        } else {
            pending_ = new CommandBatch();
            pending_->cmds.reserve(256);
        }
    }
    if (pending_->cmds.empty()) {
        pending_->cmds.swap(batch_cmds_);
        return;
    }
    for (Command& c : batch_cmds_) pending_->cmds.push_back(std::move(c));
    batch_cmds_.clear();
}

void Mixer::push(Command&& c) {
    flush_staged();  // an open effect edit goes before anything after it
    push_now(std::move(c));
}

void Mixer::push_now(Command&& c) {
    if (batch_depth_ > 0) {
        batch_cmds_.push_back(std::move(c));
        return;
    }
    std::lock_guard<platform::Mutex> lock(queue_mutex_);
    if (!pending_) {
        if (free_batches_) {
            pending_ = free_batches_;
            free_batches_ = free_batches_->next;
            pending_->next = nullptr;
            free_batch_count_--;
        } else {
            pending_ = new CommandBatch();
            pending_->cmds.reserve(256);
        }
    }
    pending_->cmds.push_back(std::move(c));
}

void Mixer::flush_to_main_locked() {
    bool pushed = false;
    if (dead_head_) {
        if (graveyard_tail_) graveyard_tail_->next_dead = dead_head_;
        else graveyard_head_ = dead_head_;
        graveyard_tail_ = dead_tail_;
        dead_head_ = dead_tail_ = nullptr;
        pushed = true;
    }
    if (done_head_) {
        if (retired_tail_) retired_tail_->next = done_head_;
        else retired_head_ = done_head_;
        retired_tail_ = done_tail_;
        done_head_ = done_tail_ = nullptr;
        pushed = true;
    }
    if (pushed) collect_pending_.store(true, std::memory_order_release);
}

Mixer::MainOpens Mixer::take_main_opens() {
    MainOpens o = main_opens_;
    main_opens_ = MainOpens();
    return o;
}

void Mixer::take_starts(int& starts, int64_t& delay_max_frames) {
    starts = frame_starts_.exchange(0);
    delay_max_frames = frame_delay_max_.exchange(0);
}

void Mixer::take_worker(int& reads, int& opens, double& seconds) {
    reads = worker_reads_.exchange(0);
    opens = worker_opens_.exchange(0);
    seconds = double(worker_ns_.exchange(0)) * 1e-9;
}

void Mixer::load_clip(const std::shared_ptr<const ClipAudio>& clip, LoadPriority priority, const Stream* guard) {
    if (!clip || clip->state() != ClipAudio::State::Pending) return;
    if (guard && (guard->cancelled.load(std::memory_order_acquire) || guard->released.load(std::memory_order_acquire)))
        return;
    if (config_.frame_driven || !loader_running_) {
        clip->read();
        return;
    }
    if (priority == LoadPriority::Urgent) {
        {
            std::lock_guard<platform::Mutex> lock(load_mutex_);
            if (guard &&
                (guard->cancelled.load(std::memory_order_acquire) || guard->released.load(std::memory_order_acquire)))
                return;
            if (!clip->claim_load()) return;  // already queued urgently
            preload_queue_.erase(
                std::remove_if(preload_queue_.begin(), preload_queue_.end(),
                               [&clip](const std::weak_ptr<const ClipAudio>& w) {
                                   auto sp = w.lock();
                                   return !sp || sp == clip;
                               }),
                preload_queue_.end());
            load_queue_.push_back(clip);
        }
        load_wake_.notify();
        return;
    }
    {
        std::lock_guard<platform::Mutex> lock(load_mutex_);
        if (guard &&
            (guard->cancelled.load(std::memory_order_acquire) || guard->released.load(std::memory_order_acquire)))
            return;
        if (clip->load_claimed() || !clip->claim_preload()) return;  // already queued urgently or for preload
        preload_queue_.emplace_back(clip);
    }
    load_wake_.notify();
}

void Mixer::cancel_load(const std::shared_ptr<const ClipAudio>& clip) {
    if (!clip || config_.frame_driven || !loader_running_) return;
    if (clip->state() == ClipAudio::State::Pending) {
        std::lock_guard<platform::Mutex> lock(streams_mutex_);
        for (const auto& s : streams_) {
            if (s.use_count() > 1 && !s->released.load() && !s->cancelled.load() && s->clip() == clip)
                return;  // a live uncancelled stream (e.g. an active one-shot) still needs this Pending clip
        }
    }
    std::vector<std::shared_ptr<const ClipAudio>> dropped;
    const std::weak_ptr<const ClipAudio> weak_clip = clip;
    bool removed_load = false;
    bool removed_preload = false;
    bool removed_prime = false;
    {
        std::lock_guard<platform::Mutex> lock(load_mutex_);
        size_t w = 0;
        for (size_t r = 0; r < load_queue_.size(); ++r) {
            if (load_queue_[r] == clip) {
                dropped.push_back(std::move(load_queue_[r]));
                removed_load = true;
            } else {
                if (w != r) load_queue_[w] = std::move(load_queue_[r]);
                ++w;
            }
        }
        load_queue_.resize(w);
        preload_queue_.erase(
            std::remove_if(preload_queue_.begin(), preload_queue_.end(),
                           [&](const std::weak_ptr<const ClipAudio>& wp) {
                               if (wp.expired()) return true;
                               if (!wp.owner_before(weak_clip) && !weak_clip.owner_before(wp)) {
                                   removed_preload = true;
                                   return true;
                               }
                               return false;
                           }),
            preload_queue_.end());
        size_t pw = 0;
        for (size_t r = 0; r < prime_queue_.size(); ++r) {
            if (prime_queue_[r].clip == clip) {
                dropped.push_back(std::move(prime_queue_[r].clip));
                removed_prime = true;
            } else {
                if (pw != r) prime_queue_[pw] = std::move(prime_queue_[r]);
                ++pw;
            }
        }
        if (removed_prime) {
            prime_queue_.resize(pw);
            std::make_heap(prime_queue_.begin(), prime_queue_.end(), [](const Prime& a, const Prime& b) {
                return a.length != b.length ? a.length > b.length : a.order > b.order;
            });
        }
        if (removed_load && clip->state() == ClipAudio::State::Pending) clip->release_load_claim();
        if (removed_preload && clip->state() == ClipAudio::State::Pending) clip->release_preload_claim();
        if (removed_prime) clip->set_prime_queued(false);
    }
    // `dropped` releases its ClipAudio references outside load_mutex_.
}

void Mixer::upgrade_clip(const std::shared_ptr<const ClipAudio>& clip) {
    if (!clip || config_.frame_driven || !loader_running_ || !clip->needs_play_upgrade()) return;
    if (!clip->claim_upgrade()) return;
    {
        std::lock_guard<platform::Mutex> lock(load_mutex_);
        upgrade_queue_.push_back(clip);
    }
    load_wake_.notify();
}

void Mixer::prewarm_vorbis_setup(int channels, int rate, uint32_t crc) {
    if (config_.frame_driven || !loader_running_ || quit_.load()) return;
    if (channels < 1 || channels > kMaxChannels || rate <= 0 || rate > kMaxSampleRate) return;
    if (audio::vorbis_setup_cached(channels, rate, crc)) return;
    {
        std::lock_guard<platform::Mutex> lock(load_mutex_);
        for (const VorbisPrewarmKey& k : vorbis_prewarm_queue_)
            if (k.channels == channels && k.rate == rate && k.crc == crc) return;
        vorbis_prewarm_queue_.push_back(VorbisPrewarmKey{channels, rate, crc});
    }
    load_wake_.notify();
}

bool Mixer::prewarm_stream(const std::shared_ptr<const ClipAudio>& clip) {
    if (!clip || clip->state() == ClipAudio::State::Failed) return false;
    if (config_.frame_driven || !loader_running_ || quit_.load()) return false;
    if (clip->load_type() != LoadType::Streaming) return false;
    if (clip->ready() && (clip->channels() < 1 || clip->channels() > kMaxChannels)) return false;

    std::shared_ptr<Stream> existing;
    {
        std::lock_guard<platform::Mutex> lock(prewarm_mutex_);
        for (auto& e : prewarmed_) {
            if (e.clip == clip) {
                e.lru = ++prewarm_lru_;
                existing = e.stream;
                break;
            }
        }
    }
    if (existing) {
        if (existing->settled() && !existing->opened()) cancel_prewarm(clip);
        else return true;
    }

    // Cap pre-warmed streams to kMaxPrewarmedStreams (each uses only a compact prefill ring until Play()).
    std::shared_ptr<Stream> evicted;
    {
        std::lock_guard<platform::Mutex> lock(prewarm_mutex_);
        if (prewarmed_.size() >= kMaxPrewarmedStreams) {
            size_t oldest = 0;
            for (size_t i = 1; i < prewarmed_.size(); i++) {
                if (prewarmed_[i].lru < prewarmed_[oldest].lru) oldest = i;
            }
            evicted = std::move(prewarmed_[oldest].stream);
            prewarmed_.erase(prewarmed_.begin() + ptrdiff_t(oldest));
        }
    }
    if (evicted) {
        evicted->cancelled.store(true, std::memory_order_release);
        evicted->released.store(true, std::memory_order_release);
    }

    const bool want_mem = clip->fully_cached();
    const Stream::Owner owner =
        (want_mem && ensure_mem_worker()) ? Stream::Owner::MemWorker : Stream::Owner::Streamer;
    auto s = std::make_shared<Stream>(clip, 0, false, owner, /*prewarm=*/true, ring_pool_);
    {
        std::lock_guard<platform::Mutex> lock(prewarm_mutex_);
        prewarmed_.push_back(PrewarmEntry{clip, s, ++prewarm_lru_});
    }
    {
        std::lock_guard<platform::Mutex> lock(streams_mutex_);
        streams_.push_back(s);
    }
    if (clip->state() == ClipAudio::State::Pending) {
        load_clip(clip, LoadPriority::Background);
    } else {
        if (clip->codec() == Codec::Vorbis) prewarm_vorbis_setup(clip->channels(), clip->rate(), clip->vorbis_crc());
        if (owner == Stream::Owner::MemWorker) mem_wake_.notify();
        else streamer_wake_.notify();
    }
    return true;
}

void Mixer::cancel_prewarm(const std::shared_ptr<const ClipAudio>& clip) {
    if (!clip) return;
    std::shared_ptr<Stream> s;
    {
        std::lock_guard<platform::Mutex> lock(prewarm_mutex_);
        for (size_t i = 0; i < prewarmed_.size(); i++) {
            if (prewarmed_[i].clip == clip) {
                s = std::move(prewarmed_[i].stream);
                prewarmed_.erase(prewarmed_.begin() + ptrdiff_t(i));
                break;
            }
        }
    }
    if (s) {
        s->cancelled.store(true, std::memory_order_release);
        s->released.store(true, std::memory_order_release);
        if (s->owner() == Stream::Owner::MemWorker) mem_wake_.notify();
        else streamer_wake_.notify();
    }
}

void Mixer::stop_clip_voices(const std::shared_ptr<const ClipAudio>& clip) {
    if (!clip) return;
    {
        std::lock_guard<platform::Mutex> lock(streams_mutex_);
        for (const auto& s : streams_) {
            if (s && s->clip() == clip) s->cancelled.store(true, std::memory_order_release);
        }
    }
    Command c(Command::StopClip);
    c.weak_clip = clip;
    push(std::move(c));
    collect();
}

Mixer::PrewarmStatus Mixer::prewarm_status(const std::shared_ptr<const ClipAudio>& clip) const {
    if (!clip) return PrewarmStatus::None;
    std::lock_guard<platform::Mutex> lock(prewarm_mutex_);
    for (const auto& e : prewarmed_) {
        if (e.clip == clip && e.stream && !e.stream->cancelled.load(std::memory_order_acquire)) {
            // Read prewarm_state_ BEFORE state_: on failure, worker stores state_=kFailed before
            // prewarm_state_=Live, so observing Live guarantees seeing is_failed==true (no torn Loaded).
            const Stream::PrewarmState ps = e.stream->prewarm_state();
            bool is_opened = false, is_failed = false;
            e.stream->state_snapshot(is_opened, is_failed);
            if (is_failed) return PrewarmStatus::Failed;
            if (ps == Stream::PrewarmState::Ready && is_opened) return PrewarmStatus::Ready;
            if (ps == Stream::PrewarmState::Queued || ps == Stream::PrewarmState::Opening ||
                ps == Stream::PrewarmState::Ready)
                return PrewarmStatus::Pending;
            return PrewarmStatus::None;
        }
    }
    return PrewarmStatus::None;
}

std::shared_ptr<Stream> Mixer::claim_prewarm(const std::shared_ptr<const ClipAudio>& clip, int64_t frame, bool loop) {
    if (!clip || frame != 0 || config_.frame_driven) return nullptr;
    std::shared_ptr<Stream> s;
    {
        std::lock_guard<platform::Mutex> lock(prewarm_mutex_);
        for (size_t i = 0; i < prewarmed_.size(); i++) {
            if (prewarmed_[i].clip == clip) {
                s = std::move(prewarmed_[i].stream);
                prewarmed_.erase(prewarmed_.begin() + ptrdiff_t(i));
                break;
            }
        }
    }
    if (!s || s->cancelled.load(std::memory_order_acquire) || s->released.load(std::memory_order_acquire))
        return nullptr;
    s->loop.store(loop, std::memory_order_release);
    for (;;) {
        const Stream::PrewarmState st = s->prewarm_state();
        if (st == Stream::PrewarmState::Ready) {
            if (s->try_transition_prewarm(Stream::PrewarmState::Ready, Stream::PrewarmState::Expanding)) {
                s->expand_ring(capacity_for(*clip, s->mixer_decodable_snapshot()));
                s->set_prewarm_state(Stream::PrewarmState::Live);
                if (s->owner() == Stream::Owner::MemWorker) mem_wake_.notify();
                else streamer_wake_.notify();
                return s;
            }
        } else if (st == Stream::PrewarmState::Queued) {
            if (s->try_transition_prewarm(Stream::PrewarmState::Queued, Stream::PrewarmState::Live)) {
                if (s->owner() == Stream::Owner::Streamer) {
                    if (clip->start_cached(0, prefill())) cached_pending_.store(true, std::memory_order_release);
                    open_pending_.store(true, std::memory_order_release);
                    streamer_wake_.notify();
                } else {
                    mem_open_pending_.store(true, std::memory_order_release);
                    mem_wake_.notify();
                }
                if (loader_running_ && !quit_.load() && clip->state() == ClipAudio::State::Pending)
                    load_clip(clip, LoadPriority::Urgent);
                return s;
            }
        } else if (st == Stream::PrewarmState::Opening) {
            if (s->try_transition_prewarm(Stream::PrewarmState::Opening, Stream::PrewarmState::Claiming)) {
                return s;
            }
        } else {
            s->cancelled.store(true, std::memory_order_release);
            s->released.store(true, std::memory_order_release);
            return nullptr;
        }
    }
}

bool Mixer::prime_clip(const std::shared_ptr<const ClipAudio>& clip) {
    if (!clip || config_.frame_driven || !loader_running_ || clip->state() != ClipAudio::State::Pending) return false;
    if (!clip->claim_prime()) return false;
    clip->set_prime_queued(true);
    {
        std::lock_guard<platform::Mutex> lock(load_mutex_);
        prime_queue_.push_back(Prime{clip->length(), prime_order_++, clip});
        std::push_heap(prime_queue_.begin(), prime_queue_.end(), [](const Prime& a, const Prime& b) {
            return a.length != b.length ? a.length > b.length : a.order > b.order;
        });
        prime_stats_.queued++;
    }
    load_wake_.notify();
    return true;
}

float Mixer::effective_bus_pitch_main(int bus_id) const {
    float p = 1.0f;
    int guard = 0;
    for (int b = bus_id; b > 0 && b < kMaxBuses && guard < kMaxBuses; b = parent_shadow_[b], guard++)
        p *= bus_pitch_shadow_[b];
    return std::isfinite(p) && p > 0.0f ? std::min(p, kMaxVoicePitch) : 1.0f;
}

Mixer::PrimeStats Mixer::prime_stats() {
    std::lock_guard<platform::Mutex> lock(load_mutex_);
    return prime_stats_;
}

size_t Mixer::capacity_for(const ClipAudio& clip, bool mixer_decodable) const {
    // Fully cached PCM clips (and clips decoded once) are decoded on the mixer thread and only need what the next
    // blocks consume. Streamed voices target stream_buffer_ms (3 s in real-time runs) or memory_buffer_ms (1 s for
    // compressed clips in memory, down to 250 ms), capped by the clip's own length above the 250 ms floor.
    if (mixer_decodable) return size_t(std::max(4096, config_.block * 4));
    const int safe_rate = std::clamp(clip.rate(), 1, kMaxSampleRate);
    const int64_t floor_frames = std::max<int64_t>(safe_rate / 4, int64_t(config_.block) * 8);
    const int want_ms = clip.in_memory() && config_.memory_buffer_ms > 0 ? config_.memory_buffer_ms : config_.stream_buffer_ms;
    const int buf_ms = std::max(250, want_ms);
    constexpr int64_t kMaxRingFrames = 16 * 1024 * 1024;
    const int64_t target_frames = std::min<int64_t>(
        kMaxRingFrames, std::max<int64_t>(floor_frames, int64_t(safe_rate) * buf_ms / 1000));
    if (clip.length() > 0 && clip.length() < target_frames)
        return size_t(std::max<int64_t>(floor_frames, clip.length()));
    return size_t(target_frames);
}

void Mixer::collect() {
    if (reseek_wake_mem_.load(std::memory_order_relaxed) &&
        reseek_wake_mem_.exchange(false, std::memory_order_acq_rel)) {
        mem_open_pending_.store(true, std::memory_order_release);
        mem_wake_.notify();
    }
    if (reseek_wake_streamer_.load(std::memory_order_relaxed) &&
        reseek_wake_streamer_.exchange(false, std::memory_order_acq_rel)) {
        open_pending_.store(true, std::memory_order_release);
        streamer_wake_.notify();
    }
    const uint64_t cyc = bus_cycle_mask_.load(std::memory_order_relaxed)
                             ? bus_cycle_mask_.exchange(0, std::memory_order_relaxed) : 0;
    if (cyc != 0) {
        RWARN_ONCE("audio", "audio bus routing cycle detected (bus_mask=0x%llx); breaking deterministically",
                   (unsigned long long)cyc);
    }
    for (uint32_t t = start_tail_.load(std::memory_order_relaxed), h = start_head_.load(std::memory_order_acquire); t != h;
         t++) {
        const StartDelay& d = start_ring_[t % kStartRing];
        if (d.record > 0 && d.record <= start_records_.size()) {
            StartRecord& sr = start_records_[d.record - 1];
            sr.delay_seconds = double(d.frames) / double(config_.rate);
            if (d.codec != Codec::None) sr.clip_codec = d.codec;
        }
        start_tail_.store(t + 1, std::memory_order_release);
    }
    Voice* dead = nullptr;
    CommandBatch* retired = nullptr;
    if (collect_pending_.load(std::memory_order_relaxed) &&
        collect_pending_.exchange(false, std::memory_order_acq_rel)) {
        std::lock_guard<platform::Mutex> lock(queue_mutex_);
        dead = graveyard_head_;
        graveyard_head_ = graveyard_tail_ = nullptr;
        retired = retired_head_;
        retired_head_ = retired_tail_ = nullptr;
    }
    bool wake_mem = false;
    bool wake_streamer = false;
    while (dead) {
        Voice* next = dead->next_dead;
        if (!config_.frame_driven && dead->stream) {
            if (dead->stream->owner() == Stream::Owner::MemWorker) wake_mem = true;
            else wake_streamer = true;
        }
        delete dead;
        dead = next;
    }
    if (wake_mem) mem_wake_.notify();
    if (wake_streamer) streamer_wake_.notify();
    // Destroy applied commands' shared_ptrs on the main thread, outside queue_mutex_, and recycle empty batches.
    constexpr size_t kMaxFreeBatches = 4;
    CommandBatch* recycle = nullptr;
    size_t recycle_count = 0;
    while (retired) {
        CommandBatch* next = retired->next;
        retired->cmds.clear();
        if (recycle_count < kMaxFreeBatches) {
            retired->next = recycle;
            recycle = retired;
            recycle_count++;
        } else {
            delete retired;
        }
        retired = next;
    }
    if (recycle) {
        std::lock_guard<platform::Mutex> lock(queue_mutex_);
        while (recycle && free_batch_count_ < kMaxFreeBatches) {
            CommandBatch* b = recycle;
            recycle = b->next;
            b->next = free_batches_;
            free_batches_ = b;
            free_batch_count_++;
        }
    }
    while (recycle) {
        CommandBatch* next = recycle->next;
        delete recycle;
        recycle = next;
    }
    const uint64_t rep_epoch = Stream::report_epoch();
    if (config_.frame_driven || rep_epoch != last_stream_report_epoch_) {
        last_stream_report_epoch_ = rep_epoch;
        collect_reports_scratch_.clear();
        collect_dead_scratch_.clear();
        {
            std::lock_guard<platform::Mutex> lock(streams_mutex_);
            for (const auto& s : streams_)
                if (s->has_report()) collect_reports_scratch_.push_back(s);
            // With worker threads, each worker frees the streams it owns once nothing else holds them
            // (take_unreferenced_locked): a stream's decoder and ring (up to seconds of audio) are not freed on the main
            // thread. Without them (frame-driven runs), move them out into pre-reserved scratch and destroy outside
            // streams_mutex_.
            if (config_.frame_driven) {
                size_t w = 0;
                for (size_t r = 0; r < streams_.size(); ++r) {
                    if (streams_[r].use_count() == 1) {
                        collect_dead_scratch_.push_back(std::move(streams_[r]));
                    } else {
                        if (w != r) streams_[w] = std::move(streams_[r]);
                        ++w;
                    }
                }
                streams_.resize(w);
            }
        }
        collect_dead_scratch_.clear();
        for (const auto& s : collect_reports_scratch_) s->report();  // the log's write outside the lock the streamer takes
        collect_reports_scratch_.clear();
    }
}

void Mixer::queue_decode(const std::shared_ptr<const ClipAudio>& clip) {
    if (!clip || config_.frame_driven || !loader_running_ || quit_.load()) return;
    if (!clip->claim_decode()) return;
    // This voice decodes as before; the clip's next ones read what the loader decodes.
    {
        std::lock_guard<platform::Mutex> lock(load_mutex_);
        decode_queue_.emplace_back(clip);
    }
    load_wake_.notify();
}

std::shared_ptr<Stream> Mixer::open_stream(const std::shared_ptr<const ClipAudio>& clip, int64_t frame, bool loop,
                                           bool* decode_flag, bool start_silent) {
    // A voice reads at most kMaxChannels per frame (Voice::chunk); FSB5 parsing and from_pcm16
    // already refuse more, this guards any other way a clip is made.
    if (clip->state() == ClipAudio::State::Failed) return nullptr;  // logged when its read failed
    // A clip not read yet has only its AudioClip's declared format, which the bank's replaces: the streamer
    // checks the channels once it is read (Stream::open).
    auto bad_channels = [&] {
        if (clip->channels() >= 1 && clip->channels() <= kMaxChannels) return false;
        RWARN("audio", "clip '%s' has %d channels; not played", clip->name().c_str(), clip->channels());
        return true;
    };
    if (clip->ready() && bad_channels()) return nullptr;
    if (!config_.frame_driven) {
        if (clip->load_type() == LoadType::Streaming && frame == 0) {
            if (std::shared_ptr<Stream> pre = claim_prewarm(clip, frame, loop)) {
                if (start_silent) pre->virtual_paused.store(true, std::memory_order_release);
                if (loader_running_ && !quit_.load()) {
                    if (clip->needs_play_upgrade()) upgrade_clip(clip);
                    else if (!start_silent && clip->wants_decode()) {
                        if (decode_flag) *decode_flag = true;
                        else queue_decode(clip);
                    }
                }
                return pre;
            }
        }
        // Fast-open ready mixer_decodable() clips (resident PCM or already decoded once) synchronously
        // without waiting behind Vorbis low_fills or worker open caps. Zero file I/O and zero decoding:
        // open_mixer_decodable() only binds a lightweight PCM/ScaledPcm16 decoder, acquires a pooled
        // ring buffer, and lets the real-time mixer thread fill on demand in mix_voice().
        if (clip->ready() && clip->mixer_decodable()) {
            const int64_t clamped = std::clamp<int64_t>(frame, 0, std::max<int64_t>(0, clip->length() - 1));
            const double t0 = now_seconds();
            if (std::unique_ptr<Decoder> d = clip->open_mixer_decodable(clamped)) {
                try {
                    const size_t capacity = capacity_for(*clip, true);
                    auto s = std::make_shared<Stream>(clip, std::move(d), capacity, loop, true, ring_pool_);
                    if (start_silent) s->virtual_paused.store(true, std::memory_order_release);
                    const double t1 = now_seconds();
                    main_opens_.opens++;
                    main_opens_.seconds += t1 - t0;
                    if (open_hook_) {
                        OpenTimes o;
                        o.clip = clip.get();
                        o.frame = clamped;
                        o.worker = false;
                        o.opener = OpenTimes::Opener::Main;
                        o.decoder_seconds = t1 - t0;
                        o.fill_seconds = 0.0;
                        o.file_seconds = 0.0;
                        o.frames = 0;
                        open_hook_(o);
                    }
                    {
                        std::lock_guard<platform::Mutex> lock(streams_mutex_);
                        streams_.push_back(s);
                    }
                    return s;
                } catch (const std::bad_alloc&) {
                    // Fall through to async worker open on transient allocation failure.
                }
            }
        }
        // Assign a single immutable owner worker for this stream's lifetime before inserting it into streams_.
        // Streams of fully-cached clips (in-memory, or streaming clips whose entire data sits in HeadBytes)
        // or deferred non-streaming clips go to mem_worker_ so they never stall behind streamer_'s disk I/O.
        const bool want_mem = clip->fully_cached() || (clip->load_type() != LoadType::Streaming && loader_running_);
        const Stream::Owner owner = (want_mem && ensure_mem_worker()) ? Stream::Owner::MemWorker : Stream::Owner::Streamer;
        auto s = std::make_shared<Stream>(clip, frame, loop, owner, /*prewarm=*/false, ring_pool_);
        if (start_silent) {
            s->virtual_paused.store(true, std::memory_order_release);
            s->skip_prefill.store(true, std::memory_order_release);
        }
        {
            std::lock_guard<platform::Mutex> lock(streams_mutex_);
            streams_.push_back(s);
            // Set cached_pending_ / open_pending_ / mem_open_pending_ after inserting s under streams_mutex_ so
            // workers cannot consume the flags and scan streams_ before s is visible.
            if (owner == Stream::Owner::Streamer) {
                if (clip->start_cached(frame, prefill())) cached_pending_.store(true, std::memory_order_release);
                open_pending_.store(true, std::memory_order_release);
            } else {
                mem_open_pending_.store(true, std::memory_order_release);
            }
        }
        if (owner == Stream::Owner::MemWorker) mem_wake_.notify();
        else streamer_wake_.notify();
        // Start urgent first-play loads and short primed-SFX full-cache upgrades immediately on loader_
        // rather than waiting for streamer_ to finish an in-progress fill().
        if (loader_running_ && !quit_.load()) {
            if (clip->state() == ClipAudio::State::Pending) load_clip(clip);
            else if (clip->needs_play_upgrade()) upgrade_clip(clip);
            else if (!start_silent && clip->wants_decode()) {
                // Defer queueing until after record_play() updates play heat via note_play(), so begin_decode()
                // on loader_ sees this play's heat when evaluating cache admission.
                if (decode_flag) *decode_flag = true;
                else queue_decode(clip);
            }
        }
        return s;
    }
    if (!clip->read() || bad_channels()) return nullptr;
    if (clip->wants_decode() && clip->claim_decode()) {
        if (decode_flag) {
            clip->note_play();
            *decode_flag = true;
        }
        clip->decode_once();
    }
    frame = std::clamp<int64_t>(frame, 0, std::max<int64_t>(0, clip->length() - 1));
    const double t0 = now_seconds();
    bool mixer_dec = false;
    std::unique_ptr<Decoder> d = clip->open(frame, &mixer_dec);
    if (!d) return nullptr;
    const size_t capacity = capacity_for(*clip, mixer_dec);
    auto s = std::make_shared<Stream>(clip, std::move(d), capacity, loop, mixer_dec, ring_pool_);
    const double t1 = now_seconds();
    // The first part now, as Unity's Play does, so the voice can start on its first block.
    const size_t first = s->fill(int64_t(std::min<size_t>(capacity, size_t(config_.block) * 4)));
    const double t2 = now_seconds();
    main_opens_.opens++;
    main_opens_.seconds += t2 - t0;
    main_opens_.file_seconds += s->file_seconds();
    if (open_hook_) {
        OpenTimes o;
        o.clip = clip.get();
        o.frame = frame;
        o.decoder_seconds = t1 - t0;
        o.fill_seconds = t2 - t1;
        o.file_seconds = s->file_seconds();
        o.frames = first;
        open_hook_(o);
    }
    {
        std::lock_guard<platform::Mutex> lock(streams_mutex_);
        streams_.push_back(s);
    }
    return s;
}

uint32_t Mixer::record_play(const std::shared_ptr<const ClipAudio>& clip, int64_t frame, double due, bool oneshot,
                            bool scheduled, bool play_noted, bool count_play) {
    const bool first = count_play ? (clip->count_play() == 0) : (clip->plays() == 0);
    if (count_play && !play_noted) clip->note_play();
    if (start_records_.size() >= start_record_cap_) {
        starts_unrecorded_++;
        return 0;
    }
    StartRecord r;
    r.clip = clip;
    r.clip_name = clip->name();
    r.clip_codec = clip->codec();
    r.due = due / double(config_.rate);
    r.first = first;
    r.oneshot = oneshot;
    r.scheduled = scheduled;
    r.clip_ready = clip->ready();
    r.start_cached = clip->start_cached(frame, size_t(config_.block) * 4);
    start_records_.push_back(std::move(r));
    return uint32_t(start_records_.size());
}

void Mixer::play(Source& s, When when, double value) {
    collect();
    if (!s.clip) {
        RWARN("audio", "AudioSource.Play: no clip");
        return;
    }
    const int64_t length = s.clip->length();
    // A clip not read yet has only its declared length: its stream clamps the start to the real one when it opens.
    const int64_t start = s.clip->ready() ? std::clamp<int64_t>(s.start_frame, 0, std::max<int64_t>(0, length - 1))
                                          : std::max<int64_t>(0, s.start_frame);
    if (s.stream) s.stream->cancelled.store(true);  // the voice of it ends: don't open it
    constexpr double kInt64Limit = 9223372036854775808.0;
    const int64_t now_dsp = dsp_frames();
    double at = -1;
    if (std::isfinite(value)) {
        if (when == When::AtDsp && value > 0) at = value * double(config_.rate);
        else if (when == When::AfterSeconds && value > 0) at = double(now_dsp) + value * double(config_.rate);
    }
    if (!std::isfinite(at) || at >= kInt64Limit) at = -1;
    const bool scheduled_future = at > double(now_dsp);
    const float init_vol = s.volume * s.attenuation;
    // PlayScheduled / PlayDelayed voices with at > now exist specifically to prefill during lookahead
    // (often starting at volume 0 for fade-in / AHDSR attack curves), so only skip prefill when muted.
    const bool start_silent =
        !config_.frame_driven &&
        (s.mute || (!scheduled_future && combine_voice_gain(init_vol, 1.0f, s.bus_input_scale) == 0.0f));
    const bool was_pending = !config_.frame_driven && !s.clip->ready();
    bool decode_flag = false;
    std::shared_ptr<Stream> stream = open_stream(s.clip, start, s.loop, &decode_flag, start_silent);
    s.serial++;
    s.seek = 0;
    s.play_frame = stream && stream->opened() ? stream->first_frame() : start;
    s.paused = false;
    s.start_frame = 0;
    s.stream = stream;
    s.active = stream != nullptr;
    s.scheduled_start = -1;
    s.decode_noted = false;
    if (!stream) {
        // Nothing will play; tell the mixer to drop the old voice.
        Command c(Command::Stop);
        c.src = s.shared;
        c.stop_one_shots = false;
        push(std::move(c));
        return;
    }
    const int64_t due_now = dsp_frames();
    const double due = std::max(at, double(due_now));
    const bool scheduled = at >= 0.0;
    if (at > double(due_now)) s.scheduled_start = at;

    s.last_catch_up_pitch = s.effective_pitch();
    if (!config_.frame_driven && !stream->opened()) {
        const double eff_pitch =
            std::min(double(s.last_catch_up_pitch) * double(effective_bus_pitch_main(s.bus_id)), double(kMaxVoicePitch));
        stream->configure_catch_up(due, eff_pitch, scheduled, bus_pitch_gen_.load(std::memory_order_acquire), false,
                                   s.shared);
    }

    auto* v = new Voice();
    v->due = due;
    v->scheduled = scheduled;
    v->record = record_play(s.clip, start, v->due, false, at > double(due_now),
                            config_.frame_driven && decode_flag, /*count_play=*/!start_silent);
    s.decode_noted = !start_silent;
    if (!config_.frame_driven && !start_silent &&
        (decode_flag || (was_pending && s.clip->ready() && s.clip->plays_since_evict() >= 2 && s.clip->wants_decode())))
        queue_decode(s.clip);
    s.record = v->record;
    v->src = s.shared;
    v->serial = s.serial;
    v->length = length;
    v->channels = s.clip->channels();
    v->clip_rate = s.clip->rate();
    v->start_at = at;
    v->volume = s.volume * s.attenuation;
    v->pitch = s.effective_pitch();
    v->pan = pan_gains(s.pan, s.spatial_pan, v->channels == 1);
    v->mute = s.mute;
    v->sort_loop = s.loop;
    v->started_silent = start_silent;
    v->priority = s.priority;
    v->ignore_listener_pause = s.ignore_listener_pause;
    v->bus_id = s.bus_id;
    v->bus_input_scale = s.bus_input_scale;
    v->reset_stream(stream, start);
    v->filters.configure(s.filters, config_.rate);
    v->zone_send = s.zone_send;
    Command c(Command::Play);
    c.src = s.shared;
    c.serial = s.serial;
    c.voice = v;
    push(std::move(c));
}

void Mixer::play_one_shot(Source& s, const std::shared_ptr<const ClipAudio>& clip, float volume_scale) {
    collect();
    if (!clip) return;
    const float init_vol = s.volume * s.attenuation;
    const float init_scale = sanitize_nonneg(volume_scale);
    const bool start_silent =
        !config_.frame_driven && (s.mute || combine_voice_gain(init_vol, init_scale, s.bus_input_scale) == 0.0f);
    const bool was_pending = !config_.frame_driven && !clip->ready();
    bool decode_flag = false;
    std::shared_ptr<Stream> stream = open_stream(clip, 0, false, &decode_flag, start_silent);
    if (!stream) return;
    s.oneshot_serial++;
    auto* v = new Voice();
    v->src = s.shared;
    v->serial = s.oneshot_serial;
    v->oneshot = true;
    v->length = clip->length();
    v->channels = clip->channels();
    v->clip_rate = clip->rate();
    v->volume = init_vol;
    v->scale = init_scale;
    v->pitch = s.effective_pitch();
    v->pan = pan_gains(s.pan, s.spatial_pan, v->channels == 1);
    v->mute = s.mute;
    v->sort_loop = false;
    v->started_silent = start_silent;
    v->priority = s.priority;
    v->ignore_listener_pause = s.ignore_listener_pause;
    v->bus_id = s.bus_id;
    v->bus_input_scale = s.bus_input_scale;
    v->paused = s.paused;
    v->due = double(dsp_frames());
    s.last_catch_up_pitch = v->pitch;
    if (!config_.frame_driven && !stream->opened()) {
        const double eff_pitch =
            std::min(double(v->pitch) * double(effective_bus_pitch_main(s.bus_id)), double(kMaxVoicePitch));
        stream->configure_catch_up(v->due, eff_pitch, false, bus_pitch_gen_.load(std::memory_order_acquire), s.paused,
                                   s.shared);
    }
    v->record = record_play(clip, 0, v->due, true, false, config_.frame_driven && decode_flag);
    if (!config_.frame_driven && !start_silent &&
        (decode_flag || (was_pending && clip->ready() && clip->plays_since_evict() >= 2 && clip->wants_decode())))
        queue_decode(clip);
    v->reset_stream(stream, 0);
    v->filters.configure(s.filters, config_.rate);
    v->zone_send = s.zone_send;
    Command c(Command::OneShot);
    c.src = s.shared;
    c.serial = s.oneshot_serial;
    c.voice = v;
    push(std::move(c));
}

void Mixer::stop(Source& s, bool stop_one_shots) {
    if (s.stream) s.stream->cancelled.store(true);  // a stream not opened yet never will be
    s.serial++;
    s.active = false;
    s.paused = false;
    s.decode_noted = false;
    s.stream.reset();
    s.start_frame = 0;
    s.scheduled_start = -1;
    Command c(Command::Stop);
    c.src = s.shared;
    c.stop_one_shots = stop_one_shots;
    if (stop_one_shots) {
        s.stop_serial++;
        s.oneshot_mark = s.oneshot_serial;
        c.serial = s.stop_serial;
    }
    push(std::move(c));
    collect();
}

void Mixer::pause(Source& s) {
    if (!main_alive(s) && s.oneshot_serial == s.oneshot_mark) return;
    s.paused = true;
    s.shared->catch_up_gen.fetch_add(1, std::memory_order_release);
    if (s.stream) s.stream->mark_catch_up_paused();
    Command c(Command::Pause);
    c.src = s.shared;
    c.paused = true;
    push(std::move(c));
}

void Mixer::unpause(Source& s) {
    if (!s.paused) return;
    s.paused = false;
    Command c(Command::Pause);
    c.src = s.shared;
    c.paused = false;
    push(std::move(c));
}

void Mixer::set_clip(Source& s, std::shared_ptr<const ClipAudio> clip) {
    if (clip == s.clip) return;
    // A new clip stops what the source plays (its one-shots go on) and releases any completed stream
    // so an idle source never pins a released runtime ClipAudio in memory.
    if (main_alive(s)) stop(s, false);
    else s.stream.reset();
    s.clip = std::move(clip);
    s.start_frame = 0;
}

void Mixer::set_loop(Source& s, bool loop) {
    s.loop = loop;
    if (s.stream) s.stream->loop.store(loop);
}

void Mixer::update_params(Source& s) {
    const float sp = s.effective_pitch();
    const double eff_pitch =
        std::min(double(sp) * double(effective_bus_pitch_main(s.bus_id)), double(kMaxVoicePitch));
    if (!std::isfinite(eff_pitch) || eff_pitch <= 0.0 || sp != s.last_catch_up_pitch) {
        s.last_catch_up_pitch = sp;
        s.shared->catch_up_gen.fetch_add(1, std::memory_order_release);
    }
    if (s.stream && !s.stream->opened()) s.stream->update_catch_up_pitch(eff_pitch);
    const bool audible_now = !s.mute && combine_voice_gain(s.volume * s.attenuation, 1.0f, s.bus_input_scale) > 0.0f;
    if (audible_now) {
        if (!s.decode_noted && s.clip && main_alive(s)) {
            s.decode_noted = true;
            const bool want = !config_.frame_driven && s.clip->wants_decode();
            s.clip->count_play();
            s.clip->note_play();
            if (want) queue_decode(s.clip);
        }
        if (s.stream && s.stream->skip_prefill.load(std::memory_order_relaxed) &&
            s.stream->skip_prefill.exchange(false, std::memory_order_acq_rel)) {
            s.stream->virtual_paused.store(false, std::memory_order_release);
            if (!s.stream->settled()) {
                if (s.stream->owner() == Stream::Owner::MemWorker) {
                    mem_open_pending_.store(true, std::memory_order_release);
                    mem_wake_.notify();
                } else {
                    if (s.clip && s.clip->start_cached(s.stream->requested_frame(), prefill()))
                        cached_pending_.store(true, std::memory_order_release);
                    open_pending_.store(true, std::memory_order_release);
                    streamer_wake_.notify();
                }
            }
        }
    }
    Command c(Command::Params);
    c.src = s.shared;
    c.volume = s.volume * s.attenuation;
    c.filters = s.filters;
    c.zone_send = s.zone_send;
    c.pitch = s.effective_pitch();
    c.pan = s.pan;
    c.spatial_pan = s.spatial_pan;
    c.mute = s.mute;
    c.priority = s.priority;
    c.ignore_listener_pause = s.ignore_listener_pause;
    push(std::move(c));
}

bool Mixer::main_alive(const Source& s) const {
    return s.active && s.shared->ended_serial.load(std::memory_order_relaxed) != s.serial;
}

void Mixer::set_position(Source& s, int64_t frame) {
    const int64_t length = s.clip ? s.clip->length() : 0;
    // A clip not read yet has only its declared length: the stream clamps to the real one when it opens.
    frame = s.clip && !s.clip->ready() ? std::max<int64_t>(0, frame)
                                       : std::clamp<int64_t>(frame, 0, std::max<int64_t>(0, length - 1));
    if (!main_alive(s) || !s.clip) {
        s.active = false;
        s.start_frame = frame;
        return;
    }
    std::shared_ptr<Stream> stream = open_stream(s.clip, frame, s.loop);
    if (!stream) return;
    if (s.stream) s.stream->cancelled.store(true);  // if it isn't open yet, the voice moves on before it is
    s.stream = stream;
    s.seek++;
    s.play_frame = stream->opened() ? stream->first_frame() : frame;
    Command c(Command::SetStream);
    c.src = s.shared;
    c.serial = s.serial;
    c.seek = s.seek;
    c.stream = std::move(stream);
    c.frame = s.play_frame;
    push(std::move(c));
    collect();
}

int64_t Mixer::position(const Source& s) const {
    if (!main_alive(s)) return s.start_frame;
    // The mixer's figure once it has the voice (or its last seek); until then where it was asked to start. A voice
    // waiting for its stream publishes that frame too.
    if (s.shared->position_tag.load(std::memory_order_acquire) == position_tag_of(s.serial, s.seek))
        return s.shared->position.load(std::memory_order_relaxed);
    return s.play_frame;
}

void Mixer::set_scheduled_start(Source& s, double dsp_time) {
    if (!main_alive(s) || s.scheduled_start < 0 || !std::isfinite(dsp_time)) return;  // Unity: only for a PlayScheduled sound not yet started
    const double at = dsp_time <= 0.0 ? 0.0 : dsp_time * double(config_.rate);
    constexpr double kInt64Limit = 9223372036854775808.0;
    if (!std::isfinite(at) || at >= kInt64Limit) return;
    Command c(Command::ScheduleStart);
    c.src = s.shared;
    c.serial = s.serial;
    c.at = at;
    s.scheduled_start = c.at;
    if (s.stream && !s.stream->opened()) s.stream->update_catch_up_due(std::max(c.at, double(dsp_frames())));
    if (s.record > 0 && s.record <= start_records_.size()) {  // its delay is from the new time (the mixer's due too)
        StartRecord& r = start_records_[s.record - 1];
        r.due = std::max(c.at, double(dsp_frames())) / double(config_.rate);
        r.scheduled = c.at > double(dsp_frames());
    }
    push(std::move(c));
}

void Mixer::set_scheduled_end(Source& s, double dsp_time) {
    if (!main_alive(s) || !std::isfinite(dsp_time)) return;
    const double at = dsp_time <= 0.0 ? 0.0 : dsp_time * double(config_.rate);
    constexpr double kInt64Limit = 9223372036854775808.0;
    if (at >= kInt64Limit) return;
    Command c(Command::ScheduleEnd);
    c.src = s.shared;
    c.serial = s.serial;
    c.at = at;
    push(std::move(c));
}

bool Mixer::is_playing(const Source& s) const {
    if (s.paused) return false;
    const SourceShared& sh = *s.shared;
    if (s.active && sh.ended_serial.load(std::memory_order_relaxed) != s.serial) return true;
    // One-shots: queued and not yet seen by the mixer, or live there with no stop queued.
    // Acquire on oneshot_seen (only when a one-shot has been queued since the last stop) pairs
    // with Command::OneShot's store so the subsequent oneshots_live load cannot observe 0 on ARMv7.
    if (s.oneshot_serial != s.oneshot_mark) {
        const uint32_t seen = sh.oneshot_seen.load(std::memory_order_acquire);
        if (int32_t(s.oneshot_serial - std::max(seen, s.oneshot_mark)) > 0) return true;
    }
    if (sh.oneshots_live.load(std::memory_order_relaxed) == 0) return false;
    // Acquire on stop_seen pairs with Command::Stop's store after end_voice() decremented oneshots_live,
    // so re-checking oneshots_live after stop_seen matches s.stop_serial cannot report stale >0 on ARMv7.
    if (sh.stop_seen.load(std::memory_order_acquire) != s.stop_serial) return false;
    return sh.oneshots_live.load(std::memory_order_relaxed) > 0;
}

bool Mixer::has_active_oneshots(const Source& s) const {
    const SourceShared& sh = *s.shared;
    if (s.oneshot_serial != s.oneshot_mark) {
        const uint32_t seen = sh.oneshot_seen.load(std::memory_order_acquire);
        if (int32_t(s.oneshot_serial - std::max(seen, s.oneshot_mark)) > 0) return true;
    }
    if (sh.oneshots_live.load(std::memory_order_relaxed) == 0) return false;
    if (sh.stop_seen.load(std::memory_order_acquire) != s.stop_serial) return false;
    return sh.oneshots_live.load(std::memory_order_relaxed) > 0;
}

void Mixer::set_listener_volume(float v) {
    listener_volume_ = sanitize_gain(v);
    Command c(Command::Listener);
    c.volume = listener_volume_;
    c.paused = listener_paused_;
    push(std::move(c));
}

void Mixer::set_listener_pause(bool paused) {
    listener_paused_ = paused;
    Command c(Command::Listener);
    c.volume = listener_volume_;
    c.paused = listener_paused_;
    push(std::move(c));
}

void Mixer::set_zone(const ReverbParams* params) {
    if (config_.reverbs_off || (!params && !zone_active_)) return;
    Command c(Command::Zone);
    if (params) {
        c.zone_params = *params;
        if (!zone_active_) {
            // Independent levels reserve both delays' full range for subsequent live edits.
            c.zone = std::make_unique<Reverb>(config_.rate, *params);
            c.bus_buf = std::make_unique<float[]>(size_t(config_.block) * 2);
        }
    }
    zone_active_ = params != nullptr;
    push(std::move(c));
}

void Mixer::ensure_bus_buf(int bus_id, std::unique_ptr<float[]>& out_buf) {
    if (bus_id <= 0 || bus_id >= kMaxBuses || bus_allocated_[bus_id]) return;
    out_buf.reset(new float[size_t(config_.block) * 2]());
    bus_allocated_[bus_id] = true;
}

void Mixer::set_bus(int bus_id, int parent_bus_id, float gain, float post_gain) {
    if (bus_id <= 0 || bus_id >= kMaxBuses) return;
    if (parent_bus_id < 0 || parent_bus_id >= kMaxBuses || parent_bus_id == bus_id) parent_bus_id = 0;
    if (parent_shadow_[bus_id] != parent_bus_id) {
        parent_shadow_[bus_id] = parent_bus_id;
        bus_pitch_gen_.fetch_add(1, std::memory_order_release);
    }
    Command c(Command::BusSet);
    c.bus_id = bus_id;
    c.parent_bus_id = parent_bus_id;
    c.bus_gain = sanitize_gain(gain);
    c.bus_post_gain = sanitize_gain(post_gain);
    ensure_bus_buf(bus_id, c.bus_buf);
    push(std::move(c));
}

Mixer::EffectEdit& Mixer::staged(int bus_id) {
    static_assert(kMaxBuses <= 64);
    if (!staged_[bus_id]) {
        staged_[bus_id] = std::make_unique<EffectEdit>();
        staged_mask_ |= uint64_t(1) << bus_id;
    }
    return *staged_[bus_id];
}

void Mixer::flush_bus(int bus_id) {
    Command c(Command::BusEffects);
    c.bus_id = bus_id;
    c.edit = std::move(staged_[bus_id]);
    staged_mask_ &= ~(uint64_t(1) << bus_id);
    push_now(std::move(c));
}

void Mixer::flush_staged() {
    if (!staged_mask_) return;
    // Keep ascending bus order and publish the frame's edits under one lock.
    begin_batch();
    while (staged_mask_) flush_bus(__builtin_ctzll(staged_mask_));
    end_batch();
}

void Mixer::clear_bus_effects(int bus_id, bool reset_state) {
    if (bus_id <= 0 || bus_id >= kMaxBuses) return;
    if (staged_[bus_id]) flush_bus(bus_id);
    BusShadow& sh = bus_shadow_[bus_id];
    if (reset_state) {
        sh = BusShadow{};
        // A reset clear drops the bus's sends too (dynamic bus reuse).
        send_shadow_[bus_id] = SendShadow{};
    } else {
        // As the mixer does: the slots that were in use keep their state, the others forget theirs.
        for (int i = sh.count; i < kMaxBusEffects; i++) sh.used[i] = false;
        sh.count = 0;
        sh.preserve = true;
    }
    EffectEdit& c = staged(bus_id);
    c.clears = true;
    c.reset_state = reset_state;
}

void Mixer::add_bus_effect(int bus_id, const BusEffect& fx) {
    if (bus_id <= 0 || bus_id >= kMaxBuses) return;
    EffectEdit& c = staged(bus_id);
    if (!c.bus_buf) ensure_bus_buf(bus_id, c.bus_buf);
    BusShadow& sh = bus_shadow_[bus_id];
    if (sh.count >= kMaxBusEffects || c.effect_count >= kMaxBusEffects) return;
    const int slot = sh.count++;
    const int at = c.effect_count++;
    c.effects[at] = fx;
    // The reverb's delay lines are allocated here, not on the mixer thread. A re-add that keeps state needs none: the
    // slot keeps its own.
    if (fx.kind == BusEffect::Kind::Reverb) {
        const int need = Reverb::pre_capacity_for(config_.rate, fx.reverb, config_.reverbs_off);
        const bool keep = sh.preserve && sh.used[slot] && sh.kind[slot] == BusEffect::Kind::Reverb && sh.reverb_pre[slot] >= need;
        if (!keep) {
            c.reverbs[at] = std::make_unique<Reverb>(config_.rate, fx.reverb, config_.reverbs_off);
            sh.reverb_pre[slot] = c.reverbs[at]->pre_capacity();
        }
    }
    sh.kind[slot] = fx.kind;
    sh.used[slot] = true;
}

bool Mixer::send_reaches(int from, int to) const {
    // Main thread: can audio from `from` reach `to` through parents and sends (as the main thread set them)?
    bool seen[kMaxBuses] = {};
    int stack[kMaxBuses];
    int top = 0;
    stack[top++] = from;
    seen[from] = true;
    while (top > 0) {
        const int b = stack[--top];
        if (b == to) return true;
        auto visit = [&](int n) {
            if (n > 0 && n < kMaxBuses && !seen[n]) {
                seen[n] = true;
                stack[top++] = n;
            }
        };
        visit(parent_shadow_[b]);
        for (int i = 0; i < send_shadow_[b].count; i++) visit(send_shadow_[b].to[i]);
    }
    return false;
}

bool Mixer::set_bus_send(int bus_id, int target_bus_id, float gain) {
    if (bus_id <= 0 || bus_id >= kMaxBuses || target_bus_id <= 0 || target_bus_id >= kMaxBuses || target_bus_id == bus_id)
        return false;
    gain = sanitize_gain(gain);
    SendShadow& sh = send_shadow_[bus_id];
    int at = -1;
    for (int i = 0; i < sh.count; i++)
        if (sh.to[i] == target_bus_id) at = i;
    if (gain > 0.0f && at < 0) {
        // A new send: refused when the bus has no slot left, or when the target already feeds this bus (a cycle).
        if (sh.count >= kMaxBusSends || send_reaches(target_bus_id, bus_id)) return false;
        sh.to[sh.count++] = target_bus_id;
    } else if (gain == 0.0f && at >= 0) {
        sh.to[at] = sh.to[--sh.count];  // the mixer frees its slot once it has ramped down
    }
    Command c(Command::BusSend);
    c.bus_id = bus_id;
    c.parent_bus_id = target_bus_id;
    c.bus_gain = gain;
    push(std::move(c));
    return true;
}

void Mixer::set_bus_pitch(int bus_id, float pitch) {
    if (bus_id <= 0 || bus_id >= kMaxBuses) return;
    const float sanitized = std::isfinite(pitch) && pitch > 0.0f ? pitch : 1.0f;
    bus_pitch_shadow_[bus_id] = sanitized;
    bus_pitch_gen_.fetch_add(1, std::memory_order_release);
    Command c(Command::BusPitch);
    c.bus_id = bus_id;
    c.pitch = sanitized;
    push(std::move(c));
}

void Mixer::set_source_bus(Source& s, int bus_id, float input_scale) {
    if (bus_id < 0 || bus_id >= kMaxBuses) bus_id = 0;
    s.bus_id = bus_id;
    s.bus_input_scale = sanitize_gain(input_scale);
    s.shared->catch_up_gen.fetch_add(1, std::memory_order_release);
    if (s.stream && !s.stream->opened()) {
        const double eff_pitch =
            std::min(double(s.effective_pitch()) * double(effective_bus_pitch_main(s.bus_id)), double(kMaxVoicePitch));
        s.stream->update_catch_up_pitch(eff_pitch);
    }
    Command c(Command::SetSourceBus);
    c.src = s.shared;
    c.bus_id = s.bus_id;
    c.bus_input_scale = s.bus_input_scale;
    push(std::move(c));
}

namespace {

const float* fft_window_table(int window_type, bool periodic) {
    constexpr int kN = Mixer::kBusTapFrames;
    struct WindowTables {
        float w[6][kN];
        explicit WindowTables(int denominator) {
            constexpr double kTwoPi = 6.28318530717958647692;
            const double inv = 1.0 / double(denominator);
            for (int i = 0; i < kN; i++) {
                const double t = double(i) * inv;
                const double p = kTwoPi * t;
                w[0][i] = 1.0f;
                w[1][i] = float(1.0 - std::fabs(2.0 * t - 1.0));
                w[2][i] = float(0.54 - 0.46 * std::cos(p));
                w[3][i] = float(0.5 * (1.0 - std::cos(p)));
                w[4][i] = float(0.42 - 0.5 * std::cos(p) + 0.08 * std::cos(2.0 * p));
                w[5][i] = float(0.35875 - 0.48829 * std::cos(p) + 0.14128 * std::cos(2.0 * p) -
                                0.01168 * std::cos(3.0 * p));
            }
        }
    };
    static const WindowTables symmetric(kN - 1), cyclic(kN);
    const WindowTables& tables = periodic ? cyclic : symmetric;
    return tables.w[window_type >= 0 && window_type <= 5 ? window_type : 0];
}

void radix2_fft(float* re, float* im, int n) {
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    constexpr double kTwoPi = 6.28318530717958647692;
    for (int len = 2; len <= n; len <<= 1) {
        const int half = len >> 1;
        const double ang = -kTwoPi / double(len);
        const double wlen_r = std::cos(ang);
        const double wlen_i = std::sin(ang);
        for (int i = 0; i < n; i += len) {
            double wr = 1.0;
            double wi = 0.0;
            for (int j = 0; j < half; j++) {
                const int u = i + j;
                const int v = u + half;
                const float tr = float(double(re[v]) * wr - double(im[v]) * wi);
                const float ti = float(double(re[v]) * wi + double(im[v]) * wr);
                re[v] = re[u] - tr;
                im[v] = im[u] - ti;
                re[u] += tr;
                im[u] += ti;
                const double next_wr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = next_wr;
            }
        }
    }
}

}  // namespace

void Mixer::set_bus_tap(int bus_id, bool enabled, bool input) {
    if (bus_id <= 0 || bus_id >= kMaxBuses) return;
    Bus::Tap& tap = input ? buses_[bus_id].input_tap : buses_[bus_id].output_tap;
    if (!tap.storage && enabled) {
        tap.storage = std::make_unique<BusTap>();
        tap.storage->enabled.store(true, std::memory_order_release);
        tap.published.store(tap.storage.get(), std::memory_order_release);
    } else if (tap.storage) {
        tap.storage->enabled.store(enabled, std::memory_order_release);
    }
}

int Mixer::get_bus_spectrum(int bus_id, float* out_magnitudes, int out_len, int window_type, bool input) const {
    if (bus_id <= 0 || bus_id >= kMaxBuses || !out_magnitudes || out_len <= 0) return 0;
    const Bus::Tap& slot = input ? buses_[bus_id].input_tap : buses_[bus_id].output_tap;
    const BusTap* tap = slot.published.load(std::memory_order_acquire);
    if (!tap || !tap->enabled.load(std::memory_order_acquire)) return 0;

    float re[BusTap::kFftSize];
    float im[BusTap::kFftSize];
    bool clean = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        const uint32_t w1 = tap->write_pos.load(std::memory_order_acquire);
        const uint32_t base = w1 - BusTap::kFftSize;
        for (uint32_t i = 0; i < BusTap::kFftSize; i++) {
            re[i] = BusTap::bits_to_float(tap->samples[(base + i) & BusTap::kRingMask].load(std::memory_order_relaxed));
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t w2 = tap->write_pos.load(std::memory_order_acquire);
        if (uint32_t(w2 - w1) <= (BusTap::kRingSize - 2 * BusTap::kFftSize)) {
            clean = true;
            break;
        }
    }
    if (!clean) return 0;

    const float* win = fft_window_table(window_type, input);
    for (int i = 0; i < kBusTapFrames; i++) {
        re[i] *= win[i];
        im[i] = 0.0f;
    }
    radix2_fft(re, im, kBusTapFrames);

    const int written = std::min(out_len, kBusSpectrumBins);
    // The input analyzer measures 0.0024414 per bin for a 0.5 impulse in a rectangular 512-frame window.
    const float scale = (input ? 2.5f : 1.0f) / float(kBusTapFrames);
    for (int i = 0; i < written; i++) {
        const float mag = std::hypot(re[i], im[i]) * scale;
        out_magnitudes[i] = !std::isfinite(mag) ? 0.0f : input ? std::min(1.0f, mag) : mag;
    }
    if (out_len > kBusSpectrumBins) {
        std::memset(out_magnitudes + kBusSpectrumBins, 0, size_t(out_len - kBusSpectrumBins) * sizeof(float));
    }
    return written;
}

// --- Mixer thread ---------------------------------------------------------------------------------

void Mixer::retire_to_dead(Voice* v) {
    v->stream->released.store(true);  // nothing will read it: the streamer neither opens nor fills it
    stats_.voices_ended++;
    v->next_dead = nullptr;
    if (dead_tail_) dead_tail_->next_dead = v;
    else dead_head_ = v;
    dead_tail_ = v;
}

void Mixer::wake_reseek(Stream::Owner owner) {
    if (owner == Stream::Owner::MemWorker) {
        mem_open_pending_.store(true, std::memory_order_release);
        if (!mem_wake_.try_notify()) reseek_wake_mem_.store(true, std::memory_order_release);
    } else {
        open_pending_.store(true, std::memory_order_release);
        if (!streamer_wake_.try_notify()) reseek_wake_streamer_.store(true, std::memory_order_release);
    }
}

bool Mixer::voice_bus_silent(const Voice& v, bool routed) const {
    if (!routed || config_.frame_driven) return false;
    if (zone_ && v.zone_send > 0.0f) return false;
    return (bus_output_silent_mask_ & (uint64_t(1) << v.bus_id)) != 0;
}

float Mixer::voice_bus_gain(const Voice& v) const {
    if (v.bus_id <= 0 || v.bus_id >= kMaxBuses) return 1.0f;
    float g = sanitize_gain(v.bus_input_scale);
    if (!(g > 0.0f)) return 0.0f;
    int guard = 0;
    for (int b = v.bus_id; b > 0 && b < kMaxBuses && guard < kMaxBuses; b = buses_[b].parent, guard++) {
        const Bus& bus = buses_[b];
        if (!bus.configured) break;
        g *= bus.target_gain;
        // Sidechain key buses and buses with active sends can still affect audible output even when post_gain == 0.
        if (bus.send_count == 0 && (bus_sidechain_mask_ & (uint64_t(1) << b)) == 0) g *= bus.target_post_gain;
        if (!(g > 0.0f) || !std::isfinite(g)) return 0.0f;
    }
    return std::isfinite(g) ? g : 0.0f;
}

float Mixer::effective_audibility(const Voice& v) const {
    if (v.paused || (paused_all_ && !v.ignore_listener_pause)) return 0.0f;
    const float eff_pitch = voice_pitch(v);
    if (!std::isfinite(eff_pitch) || eff_pitch <= 0.0f) return 0.0f;
    const float base = v.audibility(std::max(master_, master_target_));
    if (!(base > 0.0f)) return 0.0f;
    const float prod = base * voice_bus_gain(v);
    return (std::isfinite(prod) && prod > 0.0f) ? prod : 0.0f;
}

bool Mixer::voice_better(const Voice& a, const Voice& b) const {
    constexpr float kSilentAudibilityEps = 1e-5f;
    float aa = effective_audibility(a);
    float ab = effective_audibility(b);
    if (!(aa > kSilentAudibilityEps)) aa = 0.0f;
    if (!(ab > kSilentAudibilityEps)) ab = 0.0f;
    const bool aud_a = aa > 0.0f;
    const bool aud_b = ab > 0.0f;
    // Audible voices always outrank silent (muted / zero-volume / faded-bus) voices regardless of priority.
    if (aud_a != aud_b) return aud_a;
    if (a.priority != b.priority) return a.priority < b.priority;
    if (aa != ab) return aa > ab;
    // On an exact tie, prefer non-looping one-shots over looping ambience, then newer voices over stale ones.
    if (a.sort_loop != b.sort_loop) return !a.sort_loop;
    return a.seq > b.seq;
}

void Mixer::admit_voice(Voice* v) {
    v->seq = next_voice_seq_++;
    if (voice_cap_ == 0) {
        finish_voice(*v);
        stats_.stolen++;
        retire_to_dead(v);
        return;
    }
    if (voice_count_ < voice_cap_) {
        voices_[voice_count_++] = v;
        worst_valid_ = false;
        return;
    }
    // At capacity: first reclaim any slot whose voice was already ended by Stop or Play replacement in this batch.
    if (done_in_voices_ > 0) {
        for (size_t i = 0; i < voice_count_; i++) {
            if (voices_[i]->done) {
                Voice* old = voices_[i];
                voices_[i] = v;
                done_in_voices_--;
                worst_valid_ = false;
                retire_to_dead(old);
                return;
            }
        }
        done_in_voices_ = 0;
    }
    // All voice_cap_ slots hold live voices: steal the lowest-ranked voice if v outranks it, else reject v.
    if (!worst_valid_) {
        worst_idx_ = 0;
        for (size_t i = 1; i < voice_count_; i++) {
            if (voice_better(*voices_[worst_idx_], *voices_[i])) worst_idx_ = i;
        }
        worst_valid_ = true;
    }
    Voice* victim = voices_[worst_idx_];
    if (voice_better(*v, *victim)) {
        finish_voice(*victim);
        stats_.stolen++;
        voices_[worst_idx_] = v;
        worst_valid_ = false;
        retire_to_dead(victim);
    } else {
        finish_voice(*v);
        stats_.stolen++;
        retire_to_dead(v);
    }
}

void Mixer::apply(Command& c) {
    auto end_voice = [&](Voice* v) {
        if (v->done) return;
        v->done = true;
        done_in_voices_++;
        if (v->oneshot) v->src->oneshots_live.fetch_sub(1);
    };
    switch (c.type) {
        case Command::Play:
            if (c.voice->start_at < double(clock_.load(std::memory_order_relaxed))) c.voice->start_at = -1;  // late: now
            for (size_t i = 0; i < voice_count_; i++)
                if (voices_[i]->src == c.src && !voices_[i]->oneshot) end_voice(voices_[i]);
            admit_voice(c.voice);
            c.voice = nullptr;
            break;
        case Command::OneShot:
            if (c.voice->paused) c.voice->paused_at = double(clock_.load(std::memory_order_relaxed));
            c.voice->src->oneshots_live.fetch_add(1);
            admit_voice(c.voice);
            c.voice = nullptr;
            c.src->oneshot_seen.store(c.serial);
            break;
        case Command::Stop:
            for (size_t i = 0; i < voice_count_; i++)
                if (voices_[i]->src == c.src && (!voices_[i]->oneshot || c.stop_one_shots)) end_voice(voices_[i]);
            if (c.stop_one_shots) c.src->stop_seen.store(c.serial);
            break;
        case Command::StopClip:
            for (size_t i = 0; i < voice_count_; i++) {
                Voice* v = voices_[i];
                if (v->stream && v->stream->clip() &&
                    !v->stream->clip().owner_before(c.weak_clip) &&
                    !c.weak_clip.owner_before(v->stream->clip())) {
                    if (!v->oneshot) v->src->ended_serial.store(v->serial);
                    end_voice(v);
                }
            }
            break;
        case Command::Params:
            for (size_t i = 0; i < voice_count_; i++) {
                Voice* v = voices_[i];
                if (v->src == c.src) {
                    v->volume = c.volume;
                    v->filters.configure(c.filters, config_.rate);
                    v->zone_send = c.zone_send;
                    v->pitch = c.pitch;
                    v->pan = pan_gains(c.pan, c.spatial_pan, v->channels == 1);
                    v->mute = c.mute;
                    v->priority = c.priority;
                    v->ignore_listener_pause = c.ignore_listener_pause;
                    worst_valid_ = false;
                }
            }
            break;
        case Command::Pause: {
            const double now_f = double(clock_.load(std::memory_order_relaxed));
            for (size_t i = 0; i < voice_count_; i++) {
                Voice* v = voices_[i];
                if (v->src == c.src) {
                    if (c.paused && !v->paused) {
                        if (!v->started) v->paused_at = now_f;
                    } else if (!c.paused && v->paused) {
                        if (!v->started && v->paused_at >= 0.0) {
                            const double paused_dur = std::max(0.0, now_f - v->paused_at);
                            v->due += paused_dur;
                            if (v->start_at >= 0.0) v->start_at += paused_dur;
                            v->paused_at = -1.0;
                        }
                    }
                    v->paused = c.paused;
                    worst_valid_ = false;
                }
            }
            break;
        }
        case Command::SetStream: {
            const double now_f = double(clock_.load(std::memory_order_relaxed));
            bool matched = false;
            for (size_t i = 0; i < voice_count_; i++) {
                Voice* v = voices_[i];
                if (v->src == c.src && !v->oneshot && v->serial == c.serial && !v->done) {
                    // The voice waits for the new stream with its cursor still, and goes on from c.frame
                    // (mix_block), whether it had started or not. An explicit seek establishes a new
                    // playback position rather than catching up pre-seek elapsed time.
                    v->reset_stream(c.stream, c.frame);
                    if (v->filters.eq) v->filters.eq->clear_history();
                    v->seek = c.seek;
                    if (!v->started) {
                        if (!v->paused) v->due = std::max(v->start_at, now_f);
                        v->suppress_catch_up = true;
                    }
                    matched = true;
                }
            }
            if (!matched && c.stream) c.stream->released.store(true);
            break;
        }
        case Command::ScheduleStart: {
            const double now_f = double(clock_.load(std::memory_order_relaxed));
            for (size_t i = 0; i < voice_count_; i++) {
                Voice* v = voices_[i];
                if (v->src == c.src && !v->oneshot && v->serial == c.serial && !v->started) {
                    v->start_at = c.at;
                    v->scheduled = true;
                    v->due = std::max(c.at, now_f);  // its delay is from now on
                    if (v->paused) v->paused_at = now_f;
                }
            }
            break;
        }
        case Command::ScheduleEnd:
            for (size_t i = 0; i < voice_count_; i++) {
                Voice* v = voices_[i];
                if (v->src == c.src && !v->oneshot && v->serial == c.serial) v->end_at = int64_t(std::llround(c.at));
            }
            break;
        case Command::Listener:
            master_target_ = c.volume;
            if (paused_all_ != c.paused) {
                paused_all_ = c.paused;
                worst_valid_ = false;
            }
            break;
        case Command::Zone:
            if (c.zone_params && zone_) {
                zone_->configure(*c.zone_params);
            } else {
                // Return the removed zone's buffers to collect() with this command batch.
                zone_.swap(c.zone);
                zone_buf_.swap(c.bus_buf);
            }
            break;
        case Command::BusSet:
            if (c.bus_id > 0 && c.bus_id < kMaxBuses) {
                Bus& b = buses_[c.bus_id];
                if (!b.buf && c.bus_buf) b.buf = c.bus_buf.release();
                if (!b.configured) {
                    b.configured = true;
                    configured_bus_count_++;
                    bus_order_dirty_ = true;
                }
                if (b.parent != c.parent_bus_id) {
                    b.parent = c.parent_bus_id;
                    bus_order_dirty_ = true;
                }
                b.target_gain = c.bus_gain;
                b.target_post_gain = c.bus_post_gain;
                if (!b.gains_set) {
                    b.gain = b.target_gain;
                    b.post_gain = b.target_post_gain;
                    b.gains_set = true;
                }
                worst_valid_ = false;
            }
            break;
        case Command::BusEffects:
            if (c.bus_id > 0 && c.bus_id < kMaxBuses) {
                Bus& b = buses_[c.bus_id];
                EffectEdit& edit = *c.edit;
                if (!b.buf && edit.bus_buf) b.buf = edit.bus_buf.release();
                int prev_count = 0;
                if (edit.clears) {
                    prev_count = b.effect_count;
                    if (prev_count > 0) {
                        b.effect_count = 0;
                        bus_order_dirty_ = true;
                    }
                    if (edit.reset_state) {
                        b.preserve_effect_state = false;
                        b.gains_set = false;
                        for (int i = 0; i < kMaxBusEffects; i++) {
                            b.effects[i].initialized = false;
                            b.effects[i].env_l = b.effects[i].env_r = 0.0f;
                            b.effects[i].cur_gain_l = b.effects[i].cur_gain_r = 1.0f;
                        }
                        if (b.send_count > 0) bus_order_dirty_ = true;
                        b.send_count = 0;
                    } else {
                        b.preserve_effect_state = true;
                        for (int i = prev_count; i < kMaxBusEffects; i++) b.effects[i].initialized = false;
                    }
                }
                if (edit.effect_count > 0 && !b.configured) {
                    b.configured = true;
                    configured_bus_count_++;
                    bus_order_dirty_ = true;
                }
                for (int e = 0; e < edit.effect_count && b.effect_count < kMaxBusEffects; e++) {
                    BusEffectState& st = b.effects[b.effect_count++];
                    const BusEffect& fx = edit.effects[e];
                    std::unique_ptr<Reverb>& fresh = edit.reverbs[e];
                    if (fx.kind == BusEffect::Kind::Reverb) {
                        // Keep the reverb this slot had (and its tail) on a re-add that preserves state (the main
                        // thread then sent none, BusShadow); else take the new one and hand the old back to the main
                        // thread in the command.
                        const bool keep = b.preserve_effect_state && st.initialized && st.reverb &&
                                          st.kind == BusEffect::Kind::Reverb &&
                                          (!fresh || st.reverb->pre_capacity() >= fresh->pre_capacity());
                        if (!keep) {
                            Reverb* old = st.reverb;
                            st.reverb = fresh.release();
                            fresh.reset(old);
                        }
                    } else if (st.reverb) {
                        fresh.reset(st.reverb);  // the slot holds another effect now
                        st.reverb = nullptr;
                    }
                    st.configure(fx, config_.rate, config_.block, b.preserve_effect_state);
                    if (st.use_sidechain && st.sidechain_bus > 0) bus_order_dirty_ = true;
                }
                if (edit.clears) {
                    // Hand any retired slot reverbs back in the unused tail of edit.reverbs[] (guaranteed null for
                    // i >= b.effect_count == edit.effect_count) so collect() frees them on the main thread.
                    const int retire_from = edit.reset_state ? b.effect_count : std::max(prev_count, b.effect_count);
                    for (int i = retire_from; i < kMaxBusEffects; i++) {
                        if (b.effects[i].reverb) {
                            edit.reverbs[i].reset(b.effects[i].reverb);
                            b.effects[i].reverb = nullptr;
                        }
                    }
                }
            }
            break;
        case Command::BusPitch:
            if (c.bus_id > 0 && c.bus_id < kMaxBuses) {
                buses_[c.bus_id].pitch = c.pitch;
                worst_valid_ = false;
            }
            break;
        case Command::BusSend:
            if (c.bus_id > 0 && c.bus_id < kMaxBuses) {
                Bus& b = buses_[c.bus_id];
                int at = -1;
                for (int i = 0; i < b.send_count; i++)
                    if (b.send_to[i] == c.parent_bus_id) at = i;
                if (at < 0 && c.bus_gain > 0.0f) {
                    // No slot: take one whose send is on its way out (still ramping down).
                    for (int i = 0; i < b.send_count && b.send_count >= kMaxBusSends; i++)
                        if (b.send_target_gain[i] == 0.0f) remove_send(b, i);
                    if (b.send_count < kMaxBusSends && !mixer_reaches(c.parent_bus_id, c.bus_id)) {
                        at = b.send_count++;
                        b.send_to[at] = c.parent_bus_id;
                        b.send_gain[at] = 0.0f;  // ramps up from silence
                        bus_order_dirty_ = true;
                    } else {
                        sends_refused_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (at >= 0) b.send_target_gain[at] = c.bus_gain;
                worst_valid_ = false;
            }
            break;
        case Command::SetSourceBus:
            for (size_t i = 0; i < voice_count_; i++) {
                Voice* v = voices_[i];
                if (v->src == c.src) {
                    v->bus_id = c.bus_id;
                    v->bus_input_scale = c.bus_input_scale;
                    worst_valid_ = false;
                }
            }
            break;
    }
}

void Mixer::render(float* out, int frames) {
    const int block = config_.block;
    for (int done = 0; done < frames;) {
        if (block_used_ == block) {
            mix_block(block_buf_.data());
            block_used_ = 0;
        }
        const int n = std::min(frames - done, block - block_used_);
        std::memcpy(out + size_t(done) * 2, &block_buf_[size_t(block_used_) * 2], size_t(n) * 2 * sizeof(float));
        done += n;
        block_used_ += n;
    }
}

void Mixer::mix_block(float* out) {
    const ScopedFlushDenormals no_denormals;  // decaying filter states (reverb tails) never go subnormal
    const int n = config_.block;
    const int64_t now = clock_.load(std::memory_order_relaxed);
    CommandBatch* batch = nullptr;
    {
        std::unique_lock<platform::Mutex> lock(queue_mutex_, std::defer_lock);
        if (config_.frame_driven) lock.lock();
        else (void)lock.try_lock();  // never wait on the main thread; take the queue next block instead
        if (lock.owns_lock()) {
            batch = pending_;
            pending_ = nullptr;
            flush_to_main_locked();
        }
    }
    if (batch) {
        for (Command& c : batch->cmds) apply(c);
        // Hand the applied batch back to collect() rather than clearing here: commands hold shared_ptr<SourceShared>
        // and shared_ptr<Stream>, whose last reference must not run delete on the mixer thread.
        batch->next = nullptr;
        if (done_tail_) done_tail_->next = batch;
        else done_head_ = batch;
        done_tail_ = batch;
    }
    std::memset(out, 0, size_t(n) * 2 * sizeof(float));
    bool zone_input = false;
    if (zone_) std::fill_n(zone_buf_.get(), size_t(n) * 2, 0.f);
    bus_output_silent_mask_ = 0;
    if (configured_bus_count_ > 0) {
        if (bus_order_dirty_) rebuild_bus_order();
        std::memset(bus_has_audio_, 0, sizeof(bus_has_audio_));
        if (!config_.frame_driven) {
            auto tap_active = [](const Bus::Tap& slot) {
                const BusTap* tap = slot.published.load(std::memory_order_acquire);
                return tap != nullptr && tap->enabled.load(std::memory_order_acquire);
            };
            const bool master_silent = (master_ == 0.0f && master_target_ == 0.0f);
            // Reverse topological order (parents before children) so child buses observe parent silence.
            for (int oi = bus_order_count_ - 1; oi >= 0; oi--) {
                const int id = bus_order_[oi];
                const Bus& b = buses_[id];
                if (!b.configured || !b.buf) continue;
                if (tap_active(b.input_tap)) continue;
                // Steady pre-fader gain == 0 zeroes b.buf before all effects, sends, sidechain, and output taps.
                if (b.gain == 0.0f && b.target_gain == 0.0f) {
                    bus_output_silent_mask_ |= (uint64_t(1) << id);
                    continue;
                }
                if (tap_active(b.output_tap)) continue;
                if ((bus_sidechain_mask_ & (uint64_t(1) << id)) != 0) continue;
                bool has_send = false;
                for (int si = 0; si < b.send_count; si++) {
                    if (b.send_gain[si] != 0.0f || b.send_target_gain[si] != 0.0f) {
                        has_send = true;
                        break;
                    }
                }
                if (has_send) continue;
                bool has_reverb = false;
                for (int e = 0; e < b.effect_count; e++) {
                    if (b.effects[e].kind == BusEffect::Kind::Reverb && b.effects[e].reverb) {
                        has_reverb = true;
                        break;
                    }
                }
                if (has_reverb) continue;
                const bool post_zero = (b.post_gain == 0.0f && b.target_post_gain == 0.0f);
                const bool parent_silent =
                    (b.parent > 0 && b.parent < kMaxBuses && buses_[b.parent].buf != nullptr)
                        ? ((bus_output_silent_mask_ & (uint64_t(1) << b.parent)) != 0)
                        : master_silent;
                if (post_zero || parent_silent) {
                    bus_output_silent_mask_ |= (uint64_t(1) << id);
                }
            }
        }
    }

    // Voice limits: virtual_voices is enforced on admission in apply(), so voices_ never exceeds voice_cap_.
    // Here we pick which live voices that would sound this block get the real_voices audible slots, with audible
    // voices ahead of silent (muted / zero-volume / faded-bus) ones, then by priority (0 first), then audibility;
    // the rest run silently (virtual).
    //
    // AudioListener.pause (Unity's documented behaviour): sources pause except those with
    // ignoreListenerPause, dspTime is frozen, new plays start paused and scheduled starts and ends
    // are frozen in time, since they are on the DSP clock.
    order_count_ = 0;
    in_flight_reseeks_ = 0;
    reseeks_started_ = 0;
    int waiting = 0;
    for (size_t i = 0; i < voice_count_; i++) {
        Voice* v = voices_[i];
        if (v->done) continue;
        v->sort_loop = v->stream && v->stream->loop.load(std::memory_order_relaxed);
        if (v->paused || (paused_all_ && !v->ignore_listener_pause)) {
            if (!config_.frame_driven && v->stream)
                v->stream->virtual_paused.store(true, std::memory_order_relaxed);
            continue;
        }
        // Effective pitch <= 0 (source or bus pitch) pauses playback silently and must not consume a real-voice
        // slot or accumulate late-open catch-up while held; still honor scheduled ends and stream failure.
        const float eff_pitch = voice_pitch(*v);
        if (!std::isfinite(eff_pitch) || eff_pitch <= 0.0f) {
            const bool expired = v->end_at <= now || (!paused_all_ && v->end_at < now + n);
            if (expired || (!v->primed && !v->stream->opened() && v->stream->drained())) {
                finish_voice(*v);
                continue;
            }
            if (!config_.frame_driven && v->stream)
                v->stream->virtual_paused.store(true, std::memory_order_relaxed);
            if (!v->started && !paused_all_ && double(now + n) > v->due) {
                v->due += std::min(double(n), double(now + n) - v->due);
            }
            if (!v->primed && !v->stream->opened()) {
                v->waited_for_open = true;
                waiting++;
            }
            continue;
        }
        if (!v->primed) {
            const Stream& st = *v->stream;
            if (!st.opened()) {
                // Its stream isn't open yet (a first play, a seek, or a virtual-to-real worker reseek).
                // A clip that can't be read or decoded ends it; so does a scheduled end that falls in or before
                // this block.
                const bool expired = v->end_at <= now || (!paused_all_ && v->end_at < now + n);
                if (st.drained() || expired) finish_voice(*v);
                else {
                    if (v->resync_pending && v->clip_rate > 0 && config_.rate > 0) {
                        // Advance the virtual timeline while awaiting worker reseek so playback stays
                        // phase-locked to the DSP clock even across slow or blocked reseeks.
                        const double ratio = double(eff_pitch) * double(v->clip_rate) / double(config_.rate);
                        const uint64_t step = uint64_t(std::llround(ratio * 4294967296.0));
                        const uint64_t total_acc = uint64_t(v->frac) + step * uint64_t(n);
                        v->frac = uint32_t(total_acc);
                        v->cur_index += int64_t(total_acc >> 32);
                        const bool loop_now = v->sort_loop;
                        if (v->length <= 0) {
                            finish_voice(*v);
                            continue;
                        }
                        if (v->cur_index >= v->length) {
                            if (!loop_now) {
                                finish_voice(*v);
                                continue;
                            }
                            v->cur_index %= v->length;
                        }
                        v->first_frame = v->cur_index;
                        v->catch_up_frac = double(v->frac) * (1.0 / 4294967296.0);
                        v->stream->update_reseek_target(v->cur_index);
                        // Keep the reseeking voice in order_[] so it reserves its ranked real-voice slot
                        // instead of vacating it and cascading lower-ranked virtual voices into kReseeking.
                        order_[order_count_++] = v;
                    }
                    v->waited_for_open = true;
                    waiting++;
                }
                continue;
            }
            // The clip's own format now that it is read (a deferred clip had its declared one), and where the
            // stream starts (clamped to the clip).
            v->channels = st.channels();
            v->clip_rate = st.clip()->rate();
            v->mixer_fills = config_.frame_driven || !st.streamer_filled();
            v->length = st.clip()->length();
            if (v->resync_pending) {
                const bool loop_now = v->sort_loop;
                if (v->length <= 0) {
                    finish_voice(*v);
                    continue;
                }
                const int64_t actual_start = st.first_frame();
                int64_t delta = v->cur_index - actual_start;
                if (delta < 0 && loop_now) delta = ((delta % v->length) + v->length) % v->length;
                const double ratio = double(eff_pitch) * double(v->clip_rate) / double(config_.rate);
                const uint64_t step = uint64_t(std::llround(ratio * 4294967296.0));
                const uint64_t block_need = ((uint64_t(v->frac) + step * uint64_t(n)) >> 32) + 2;
                const int64_t min_have =
                    loop_now ? int64_t(block_need)
                             : std::min<int64_t>(int64_t(block_need), std::max<int64_t>(0, v->length - v->cur_index));
                const int64_t want_after_skip = std::min<int64_t>(min_have, int64_t(prefill()));
                const size_t avail = st.available();
                const bool can_skip = (delta == 0) || (delta > 0 && int64_t(avail) >= delta + want_after_skip);
                if (!can_skip && v->resync_retries < Voice::kMaxResyncRetries) {
                    // Reseek fell too far behind the DSP clock (or loop turned off after a wrap): advance
                    // across this silent block and request a fresh reseek directly to the current position
                    // (bounded per promotion so persistently slow storage cannot silence playback forever).
                    if (v->end_at <= now || (!paused_all_ && v->end_at < now + n)) {
                        finish_voice(*v);
                        continue;
                    }
                    const uint64_t total_acc = uint64_t(v->frac) + step * uint64_t(n);
                    v->frac = uint32_t(total_acc);
                    v->cur_index += int64_t(total_acc >> 32);
                    if (v->cur_index >= v->length) {
                        if (!loop_now) {
                            finish_voice(*v);
                            continue;
                        }
                        v->cur_index %= v->length;
                    }
                    v->first_frame = v->cur_index;
                    v->catch_up_frac = double(v->frac) * (1.0 / 4294967296.0);
                    v->resync_retries++;
                    v->stream->request_reseek(v->cur_index, 0, uint32_t(total_acc >> 32));
                    wake_reseek(st.owner());
                    order_[order_count_++] = v;
                    v->waited_for_open = true;
                    waiting++;
                    continue;
                }
                if (can_skip) {
                    if (delta > 0) v->stream->skip(size_t(delta));
                    v->first_frame = v->cur_index;
                } else {
                    // Retries exhausted on persistently slow storage: play directly from the prefill
                    // already decoded at actual_start rather than discarding it or risking an underrun.
                    v->first_frame = v->cur_index = actual_start;
                }
                v->catch_up_frac = double(v->frac) * (1.0 / 4294967296.0);
                v->resync_pending = false;
                v->resync_retries = 0;
                if (config_.trace_underruns) {
                    v->last_resync_dsp = now;
                    v->resync_available = st.available();
                }
            } else {
                v->first_frame = v->cur_index = st.first_frame();
                v->catch_up_frac = 0.0;
            }
            // Late-open cursor catch-up: when a PlayScheduled voice (explicit DSP schedule anchor), a looping
            // clip (>= 2 s), or a long music-length track (>= 10 s) opens more than one DSP block past its due
            // time, advance its cursor by the missed elapsed frames so it lands phase-locked to the DSP timeline
            // and to PlayScheduled sibling layers instead of permanently lagging. Unscheduled non-looping SFX
            // (< 10 s) and prompt opens (<= 1 block) stay intact at frame 0 so attack transients are never chopped.
            const bool loop_now = v->sort_loop;
            const bool is_long_clip = is_catch_up_clip(v->length, v->clip_rate, loop_now);
            const int64_t worker_skipped = st.catch_up_skipped();
            const double eff_due =
                (v->clip_rate > 0 && config_.rate > 0)
                    ? effective_catch_up_due(v->due, v->scheduled, double(eff_pitch), v->clip_rate, config_.rate)
                    : v->due;
            const bool unscheduled_late = is_long_clip && v->waited_for_open && (double(now) - eff_due) > double(n);
            const bool catch_up_eligible = !config_.frame_driven && !v->started && !v->suppress_catch_up &&
                                           (v->scheduled || unscheduled_late || worker_skipped > 0);
            if (catch_up_eligible) {
                if (v->clip_rate > 0 && config_.rate > 0) {
                    const double ratio = double(eff_pitch) * double(v->clip_rate) / double(config_.rate);
                    const double missed_clip_d = (double(now) - eff_due) * ratio;
                    if (std::isfinite(missed_clip_d) && (missed_clip_d > 0.0 || worker_skipped > 0)) {
                        if (v->length <= 0) {
                            finish_voice(*v);
                            continue;
                        }
                        const int64_t base = std::clamp<int64_t>(st.requested_frame(), 0, v->length - 1);
                        constexpr double kInt64MaxD = 9223372036854774784.0;
                        const int64_t total_missed =
                            missed_clip_d <= 0.0
                                ? 0
                                : (missed_clip_d >= kInt64MaxD ? INT64_MAX : int64_t(std::floor(missed_clip_d)));
                        int64_t target = 0;
                        if (!loop_now) {
                            if (total_missed >= v->length - base) {
                                finish_voice(*v);
                                continue;
                            }
                            target = base + total_missed;
                        } else {
                            target = (base + (total_missed % v->length)) % v->length;
                        }
                        const int64_t remaining = total_missed - worker_skipped;
                        if (v->mixer_fills) {
                            if (target != v->first_frame) {
                                if (!v->stream->seek_mixer(target)) {
                                    finish_voice(*v);
                                    continue;
                                }
                                v->first_frame = v->cur_index = target;
                            }
                        } else if (remaining < 0) {
                            // Worker catch-up overshot target (e.g. concurrent pitch drop or pause mid-open):
                            // request a lock-free worker re-seek back to `target` before priming this voice.
                            v->stream->request_reseek(target, total_missed);
                            wake_reseek(st.owner());
                            v->waited_for_open = true;
                            waiting++;
                            continue;
                        } else if (remaining > 0) {
                            if (st.prefill_skipped()) {
                                v->first_frame = v->cur_index = target;
                                v->resync_stream = true;
                            } else {
                                const size_t avail = st.available();
                                const size_t drop = remaining >= int64_t(avail) ? avail : size_t(remaining);
                                const size_t dropped = v->stream->skip(drop);
                                v->missing += remaining - int64_t(dropped);
                                v->first_frame = v->cur_index = target;
                            }
                        } else {
                            v->first_frame = v->cur_index = target;
                        }
                        if (missed_clip_d > 0.0) {
                            const double frac_part = missed_clip_d - std::floor(missed_clip_d);
                            if (frac_part > 0.0 && frac_part < 1.0) v->catch_up_frac = frac_part;
                        }
                    }
                }
            }
            if (!v->mixer_fills && st.prefill_skipped()) v->resync_stream = true;
            if (!v->started) {
                const int64_t k0 = first_output(*v, now);
                if (v->end_at < now + n && v->end_at <= k0) {
                    finish_voice(*v);
                    continue;
                }
                if (k0 >= now + n) continue;
            }
        }
        order_[order_count_++] = v;
    }
    waiting_.store(waiting, std::memory_order_relaxed);
    if (int(order_count_) > config_.real_voices) {
        // Arrival sequence breaks ties (as a stable sort would), without stable_sort's temporary buffer.
        std::sort(order_.get(), order_.get() + order_count_,
                  [this](const Voice* a, const Voice* b) { return voice_better(*a, *b); });
        stats_.virtual_blocks++;
    }
    if (order_count_ > stats_.peak_voices) stats_.peak_voices = order_count_;
    for (size_t i = 0; i < order_count_; i++) {
        Voice* v = order_[i];
        const bool real_slot = int(i) < config_.real_voices;
        const bool routed = v->bus_id > 0 && v->bus_id < kMaxBuses && buses_[v->bus_id].buf != nullptr;
        const bool bus_silent = voice_bus_silent(*v, routed);
        const float own_gain =
            routed ? combine_voice_gain(v->volume, v->scale * v->bus_input_scale, 1.0f)
                   : combine_voice_gain(v->volume, v->scale, std::max(master_, master_target_));
        const bool loop_now = v->stream && v->stream->loop.load(std::memory_order_relaxed);
        const bool bus_virt_silent =
            bus_silent && (loop_now || (v->clip_rate > 0 && v->length >= int64_t(v->clip_rate) * kLongOneShotCatchUpSeconds));
        const bool silent_virt =
            !config_.frame_driven && !v->mixer_fills && (v->mute || own_gain == 0.0f || bus_virt_silent) &&
            (v->started_silent || v->silent_blocks >= Voice::kSilentVirtualBlocks) &&
            (!v->gains_set || (v->gains.ll == 0.0f && v->gains.lr == 0.0f &&
                               v->gains.rl == 0.0f && v->gains.rr == 0.0f));
        const bool want_paused = !real_slot || silent_virt;
        const bool prev_paused = v->stream->virtual_paused.exchange(want_paused, std::memory_order_relaxed);
        if (v->resync_pending && !v->stream->opened()) {
            if (!want_paused) {
                if (!v->stream->prefill_skipped()) in_flight_reseeks_++;
                if (prev_paused) wake_reseek(v->stream->owner());
            }
        }
    }
    // Link same-source voices for a single distortion pass. Keep their real/virtual
    // slots in the sorted order, including when one-shots have different gains.
    for (size_t i = order_count_; i > 0; --i) {
        auto* v = order_[i - 1];
        if (v->resync_pending) continue;
        if (v->filters.params.distortion > 0)
            v->next_distorted = std::exchange(v->src->first_distorted, i);
    }
    for (size_t i = 0; i < order_count_; i++) {
        Voice* v = order_[i];
        if (v->done || v->resync_pending ||
            (v->filters.params.distortion > 0 && !v->src->first_distorted))
            continue;
        const bool audible = int(i) < config_.real_voices;
        const bool routed = v->bus_id > 0 && v->bus_id < kMaxBuses && buses_[v->bus_id].buf != nullptr;
        const bool bus_silent = voice_bus_silent(*v, routed);
        const float mix_slot_gain =
            bus_silent ? 0.0f
                       : (routed ? combine_voice_gain(v->volume, v->scale * v->bus_input_scale, 1.0f)
                                 : combine_voice_gain(v->volume, v->scale, std::max(master_, master_target_)));
        const bool silent_no_ramp = !config_.frame_driven && v->filters.params.distortion <= 0 &&
                                    (!audible || v->mute || mix_slot_gain == 0.0f) &&
                                    (!v->gains_set || (v->gains.ll == 0.0f && v->gains.lr == 0.0f &&
                                                       v->gains.rl == 0.0f && v->gains.rr == 0.0f));
        float* dst = out;
        if (routed && !silent_no_ramp) {
            dst = buses_[v->bus_id].buf;
            if (!bus_has_audio_[v->bus_id]) {
                std::memset(dst, 0, size_t(n) * 2 * sizeof(float));
                bus_has_audio_[v->bus_id] = true;
            }
        }
        const bool send = !silent_no_ramp && zone_ && v->zone_send > 0;
        zone_input |= send;
        if (v->filters.params.distortion > 0) {
            mix_distorted(*v, dst, now, n, routed);
        } else if (send) {
            // Stage only voices that need a second destination. This buffer is idle for clean voices.
            float* buf = distortion_buf_.data();
            std::fill_n(buf, size_t(n) * 2, 0.f);
            mix_voice(*v, buf, now, n, audible, routed);
            for (int j = 0; j < n * 2; ++j) {
                dst[j] += buf[j];
                zone_buf_[j] += buf[j] * v->zone_send;
            }
        } else {
            mix_voice(*v, dst, now, n, audible, routed);
        }
    }

    // Retire finished voices; the main thread frees them (collect()).
    bool wake_mem = false;
    bool wake_streamer = false;
    for (size_t i = 0; i < voice_count_;) {
        Voice* v = voices_[i];
        if (!v->done) {
            if (!v->oneshot) {
                // A voice waiting for its stream (not primed) is where it will start.
                v->src->position.store(v->primed ? v->cur_index : v->first_frame, std::memory_order_relaxed);
                v->src->position_tag.store(position_tag_of(v->serial, v->seek), std::memory_order_release);
            }
            if (!config_.frame_driven && v->stream && v->stream->streamer_filled() &&
                !v->stream->prefill_skipped() &&
                !v->stream->virtual_paused.load(std::memory_order_relaxed) && v->stream->wants_fill()) {
                if (v->stream->owner() == Stream::Owner::MemWorker) wake_mem = true;
                else wake_streamer = true;
            }
            i++;
            continue;
        }
        voices_[i] = voices_[--voice_count_];
        worst_valid_ = false;
        retire_to_dead(v);
    }
    if (wake_mem) mem_wake_.try_notify();
    if (wake_streamer) streamer_wake_.try_notify();
    done_in_voices_ = 0;
    if (config_.frame_driven && (dead_head_ || done_head_)) {
        std::lock_guard<platform::Mutex> lock(queue_mutex_);
        flush_to_main_locked();
    }

    if (configured_bus_count_ > 0) process_buses(out, n);
    if (zone_ && (zone_input || zone_->ringing())) {
        zone_->process(zone_buf_.get(), n);
        add_buffer(out, zone_buf_.get(), n * 2);
    }

    // Listener volume, ramped.
    if (master_ != master_target_ || master_ != 1.0f) {
        scale_stereo_ramped(out, n, master_, master_target_);
        master_ = master_target_;
    }

    // Output peak limiter: 0 dBFS threshold, instant attack, ~100 ms stereo-linked release.
    apply_output_limiter(out, n, limiter_attenuation_, limiter_release_coeff_);
    stats_.blocks++;
    if (!paused_all_) clock_.store(now + n, std::memory_order_release);
}

void Mixer::remove_send(Bus& b, int i) {
    b.send_count--;
    b.send_to[i] = b.send_to[b.send_count];
    b.send_gain[i] = b.send_gain[b.send_count];
    b.send_target_gain[i] = b.send_target_gain[b.send_count];
    bus_order_dirty_ = true;
}

bool Mixer::mixer_reaches(int from, int to) const {
    // Mixer thread: can audio from `from` reach `to` through parents and sends?
    bool seen[kMaxBuses] = {};
    int stack[kMaxBuses];
    int top = 0;
    stack[top++] = from;
    seen[from] = true;
    while (top > 0) {
        const int b = stack[--top];
        if (b == to) return true;
        auto visit = [&](int n) {
            if (n > 0 && n < kMaxBuses && !seen[n]) {
                seen[n] = true;
                stack[top++] = n;
            }
        };
        visit(buses_[b].parent);
        for (int i = 0; i < buses_[b].send_count; i++) visit(buses_[b].send_to[i]);
    }
    return false;
}

void Mixer::rebuild_bus_order() {
    bus_order_dirty_ = false;
    bus_order_count_ = 0;
    bus_sidechain_mask_ = 0;
    uint64_t adj[kMaxBuses] = {};
    int indeg[kMaxBuses] = {};
    auto add_edge = [&](int from, int to) {
        if (from <= 0 || from >= kMaxBuses || to <= 0 || to >= kMaxBuses || from == to) return;
        if (!buses_[from].configured || !buses_[to].configured) return;
        const uint64_t bit = uint64_t(1) << to;
        if ((adj[from] & bit) == 0) {
            adj[from] |= bit;
            indeg[to]++;
        }
    };
    for (int id = 1; id < kMaxBuses; id++) {
        const Bus& b = buses_[id];
        if (!b.configured) continue;
        if (b.parent > 0) add_edge(id, b.parent);
        for (int i = 0; i < b.send_count; i++) add_edge(id, b.send_to[i]);
        for (int e = 0; e < b.effect_count; e++) {
            const BusEffectState& fx = b.effects[e];
            if (fx.kind == BusEffect::Kind::Compressor && fx.use_sidechain && fx.sidechain_bus > 0 &&
                fx.sidechain_bus < kMaxBuses) {
                bus_sidechain_mask_ |= uint64_t(1) << fx.sidechain_bus;
                add_edge(fx.sidechain_bus, id);
            }
        }
    }
    int queue[kMaxBuses];
    int qhead = 0, qtail = 0;
    bool emitted[kMaxBuses] = {};
    for (int id = 1; id < kMaxBuses; id++) {
        if (buses_[id].configured && indeg[id] == 0) queue[qtail++] = id;
    }
    while (qhead < qtail) {
        const int u = queue[qhead++];
        emitted[u] = true;
        bus_order_[bus_order_count_++] = u;
        uint64_t mask = adj[u];
        for (int v = 1; v < kMaxBuses && mask != 0; v++) {
            const uint64_t bit = uint64_t(1) << v;
            if ((mask & bit) != 0) {
                mask &= ~bit;
                if (--indeg[v] == 0) queue[qtail++] = v;
            }
        }
    }
    // Break any invalid cycle deterministically so no configured bus is dropped.
    uint64_t cycle_mask = 0;
    for (int id = 1; id < kMaxBuses; id++) {
        if (buses_[id].configured && !emitted[id]) {
            bus_order_[bus_order_count_++] = id;
            cycle_mask |= uint64_t(1) << id;
        }
    }
    if (cycle_mask != 0) bus_cycle_mask_.fetch_or(cycle_mask, std::memory_order_relaxed);
}

namespace {
// Fast positive-base power (x > 0) for per-sample compressor gain curves:
// IEEE-754 log2/exp2 polynomial accurate within < 0.002 dB without calling libm powf per sample.
inline float fast_powf_pos(float x, float p) {
    uint32_t bits;
    std::memcpy(&bits, &x, sizeof(bits));
    const float e = float(int32_t((bits >> 23) & 0xFFu) - 127);
    const uint32_t m_bits = (bits & 0x007FFFFFu) | 0x3F800000u;
    float m;
    std::memcpy(&m, &m_bits, sizeof(m));
    // Minimax log2(m) on [1, 2]: max error < 1.5e-4
    const float u = m - 1.0f;
    const float log2_x = e + u * (1.4426950f + u * (-0.7213475f + u * (0.4808983f - u * 0.2022458f)));
    const float y = std::clamp(log2_x * p, -126.0f, 126.0f);
    const float yi = std::floor(y);
    const float f = y - yi;
    // Minimax 2^f on [0, 1]: max relative error < 2e-4
    const float exp2_f = 1.0f + f * (0.6931472f + f * (0.2402265f + f * (0.0555041f + f * 0.0111222f)));
    const uint32_t scale_bits = uint32_t(int32_t(yi) + 127) << 23;
    float scale;
    std::memcpy(&scale, &scale_bits, sizeof(scale));
    return scale * exp2_f;
}

void apply_compressor_block(float* buf, const float* det_buf, int n, bool linked, bool fast_attack, float thresh_lin,
                            float inv_thresh_lin, float slope, float makeup_lin, float atk_coeff, float rel_coeff,
                            float atk_sample_coeff, float rel_sample_coeff, float& env_l, float& env_r,
                            float& cur_gain_l, float& cur_gain_r, bool apply_audio) {
    for (int base = 0; base < n; base += kCompSubBlock) {
        const int end = std::min(n, base + kCompSubBlock);
        const int len = end - base;
        if (linked) {
            float det = 0.0f;
            if (det_buf) {
                float pk_sq = 0.0f;
                for (int j = base; j < end; j++) {
                    const float l = det_buf[2 * j];
                    const float r = det_buf[2 * j + 1];
                    if (!std::isfinite(l) || !std::isfinite(r)) continue;
                    const float sq = l * l + r * r;
                    if (sq > pk_sq) pk_sq = sq;
                }
                det = pk_sq > 0.0f ? std::sqrt(pk_sq) : 0.0f;
            }
            // Run per-sample on rising fast-attack transients so 0.1-2 ms attacks clamp transients like FMOD.
            if (fast_attack && slope < 0.0f && det > thresh_lin && det > env_l * 1.05f) {
                float g_last = cur_gain_l;
                for (int j = base; j < end; j++) {
                    float dj = 0.0f;
                    if (det_buf) {
                        const float l = det_buf[2 * j];
                        const float r = det_buf[2 * j + 1];
                        if (std::isfinite(l) && std::isfinite(r)) {
                            const float sq = l * l + r * r;
                            dj = sq > 0.0f ? std::sqrt(sq) : 0.0f;
                        }
                    }
                    env_l = dj + (env_l - dj) * (dj > env_l ? atk_sample_coeff : rel_sample_coeff);
                    if (env_l < 1e-12f) env_l = 0.0f;
                    g_last = makeup_lin;
                    if (env_l > thresh_lin) g_last *= fast_powf_pos(env_l * inv_thresh_lin, slope);
                    if (apply_audio && g_last != 1.0f) {
                        buf[2 * j] *= g_last;
                        buf[2 * j + 1] *= g_last;
                    }
                }
                cur_gain_l = g_last;
                continue;
            }
            const float coeff = det > env_l ? atk_coeff : rel_coeff;
            env_l = det + (env_l - det) * coeff;
            if (env_l < 1e-12f) env_l = 0.0f;
            float g_tgt = makeup_lin;
            if (env_l > thresh_lin && slope < 0.0f) g_tgt *= std::pow(env_l * inv_thresh_lin, slope);
            if (apply_audio && (cur_gain_l != 1.0f || g_tgt != 1.0f)) {
                const float g0 = cur_gain_l;
                const float dg = (g_tgt - g0) / float(len);
                for (int j = base; j < end; j++) {
                    const float g = g0 + dg * float(j - base + 1);
                    buf[2 * j] *= g;
                    buf[2 * j + 1] *= g;
                }
            }
            cur_gain_l = g_tgt;
        } else {
            float det_l = 0.0f, det_r = 0.0f;
            if (det_buf) {
                for (int j = base; j < end; j++) {
                    const float a = std::fabs(det_buf[2 * j]);
                    const float b = std::fabs(det_buf[2 * j + 1]);
                    if (std::isfinite(a) && a > det_l) det_l = a;
                    if (std::isfinite(b) && b > det_r) det_r = b;
                }
            }
            if (fast_attack && slope < 0.0f &&
                ((det_l > thresh_lin && det_l > env_l * 1.05f) || (det_r > thresh_lin && det_r > env_r * 1.05f))) {
                float gl_last = cur_gain_l, gr_last = cur_gain_r;
                for (int j = base; j < end; j++) {
                    float a = 0.0f, b = 0.0f;
                    if (det_buf) {
                        const float fa = std::fabs(det_buf[2 * j]);
                        const float fb = std::fabs(det_buf[2 * j + 1]);
                        if (std::isfinite(fa)) a = fa;
                        if (std::isfinite(fb)) b = fb;
                    }
                    env_l = a + (env_l - a) * (a > env_l ? atk_sample_coeff : rel_sample_coeff);
                    env_r = b + (env_r - b) * (b > env_r ? atk_sample_coeff : rel_sample_coeff);
                    if (env_l < 1e-12f) env_l = 0.0f;
                    if (env_r < 1e-12f) env_r = 0.0f;
                    gl_last = makeup_lin;
                    gr_last = makeup_lin;
                    if (env_l > thresh_lin) gl_last *= fast_powf_pos(env_l * inv_thresh_lin, slope);
                    if (env_r > thresh_lin) gr_last *= fast_powf_pos(env_r * inv_thresh_lin, slope);
                    if (apply_audio) {
                        if (gl_last != 1.0f) buf[2 * j] *= gl_last;
                        if (gr_last != 1.0f) buf[2 * j + 1] *= gr_last;
                    }
                }
                cur_gain_l = gl_last;
                cur_gain_r = gr_last;
                continue;
            }
            env_l = det_l + (env_l - det_l) * (det_l > env_l ? atk_coeff : rel_coeff);
            env_r = det_r + (env_r - det_r) * (det_r > env_r ? atk_coeff : rel_coeff);
            if (env_l < 1e-12f) env_l = 0.0f;
            if (env_r < 1e-12f) env_r = 0.0f;
            float gl_tgt = makeup_lin;
            float gr_tgt = makeup_lin;
            if (env_l > thresh_lin && slope < 0.0f) gl_tgt *= std::pow(env_l * inv_thresh_lin, slope);
            if (env_r > thresh_lin && slope < 0.0f) gr_tgt *= std::pow(env_r * inv_thresh_lin, slope);
            if (apply_audio && (cur_gain_l != 1.0f || gl_tgt != 1.0f || cur_gain_r != 1.0f || gr_tgt != 1.0f)) {
                const float gl0 = cur_gain_l, gr0 = cur_gain_r;
                const float dgl = (gl_tgt - gl0) / float(len);
                const float dgr = (gr_tgt - gr0) / float(len);
                for (int j = base; j < end; j++) {
                    const float k = float(j - base + 1);
                    buf[2 * j] *= gl0 + dgl * k;
                    buf[2 * j + 1] *= gr0 + dgr * k;
                }
            }
            cur_gain_l = gl_tgt;
            cur_gain_r = gr_tgt;
        }
    }
}

void apply_limiter_block(float* buf, int n, bool linked, float ceiling_lin, float max_gain_lin, float rel_coeff,
                         float& env_l, float& env_r) {
    if (linked) {
        for (int i = 0; i < n; i++) {
            const float l = buf[2 * i];
            const float r = buf[2 * i + 1];
            const float a = std::fabs(l);
            const float b = std::fabs(r);
            if (!std::isfinite(a) || !std::isfinite(b)) {
                buf[2 * i] = 0.0f;
                buf[2 * i + 1] = 0.0f;
                continue;
            }
            const float raw_pk = a > b ? a : b;
            const float pk = raw_pk * max_gain_lin;
            env_l *= rel_coeff;
            if (pk > env_l) env_l = pk;
            if (env_l < ceiling_lin) env_l = ceiling_lin;
            float g = env_l > ceiling_lin ? (max_gain_lin * ceiling_lin / env_l) : max_gain_lin;
            if (raw_pk * g > ceiling_lin) g = ceiling_lin / raw_pk;
            buf[2 * i] = l * g;
            buf[2 * i + 1] = r * g;
        }
    } else {
        for (int i = 0; i < n; i++) {
            for (int c = 0; c < 2; c++) {
                float& env = (c == 0) ? env_l : env_r;
                const float s = buf[2 * i + c];
                const float a = std::fabs(s);
                if (!std::isfinite(a)) {
                    buf[2 * i + c] = 0.0f;
                    continue;
                }
                const float pk = a * max_gain_lin;
                env *= rel_coeff;
                if (pk > env) env = pk;
                if (env < ceiling_lin) env = ceiling_lin;
                float g = env > ceiling_lin ? (max_gain_lin * ceiling_lin / env) : max_gain_lin;
                if (a * g > ceiling_lin) g = ceiling_lin / a;
                buf[2 * i + c] = s * g;
            }
        }
    }
}
}  // namespace

void Mixer::process_buses(float* out, int n) {
    if (bus_order_dirty_) rebuild_bus_order();
    for (int oi = 0; oi < bus_order_count_; oi++) {
        const int id = bus_order_[oi];
        Bus& b = buses_[id];
        if (!b.configured || !b.buf) continue;
        if (!bus_has_audio_[id]) {
            // A reverb still ringing keeps the bus going on silence, for its tail.
            for (int e = 0; e < b.effect_count; e++) {
                const BusEffectState& fx = b.effects[e];
                if (fx.kind == BusEffect::Kind::Reverb && fx.reverb && fx.reverb->ringing()) {
                    std::memset(b.buf, 0, size_t(n) * 2 * sizeof(float));
                    bus_has_audio_[id] = true;
                    break;
                }
            }
        }
        if (!bus_has_audio_[id]) {
            b.gain = b.target_gain;
            b.post_gain = b.target_post_gain;
            // Its sends carry nothing now: they take their gains, and those turned off give their slots back.
            for (int i = 0; i < b.send_count;) {
                b.send_gain[i] = b.send_target_gain[i];
                if (b.send_gain[i] == 0.0f) remove_send(b, i);
                else i++;
            }
            for (int e = 0; e < b.effect_count; e++) {
                BusEffectState& fx = b.effects[e];
                if (fx.kind == BusEffect::Kind::Compressor) {
                    const float* sc_buf = (fx.use_sidechain && fx.sidechain_bus > 0 && bus_has_audio_[fx.sidechain_bus])
                                              ? buses_[fx.sidechain_bus].buf
                                              : nullptr;
                    if (sc_buf) {
                        apply_compressor_block(nullptr, sc_buf, n, fx.linked, fx.fast_attack, fx.thresh_lin,
                                               fx.inv_thresh_lin, fx.slope, fx.makeup_lin, fx.atk_coeff, fx.rel_coeff,
                                               fx.atk_sample_coeff, fx.rel_sample_coeff, fx.env_l, fx.env_r,
                                               fx.cur_gain_l, fx.cur_gain_r, false);
                    } else if (fx.env_l > 0.0f || fx.env_r > 0.0f) {
                        fx.env_l *= fx.block_rel_coeff;
                        fx.env_r *= fx.block_rel_coeff;
                        if (fx.env_l < 1e-12f) fx.env_l = 0.0f;
                        if (fx.env_r < 1e-12f) fx.env_r = 0.0f;
                        fx.cur_gain_l = fx.makeup_lin *
                                        (fx.env_l > fx.thresh_lin && fx.slope < 0.0f
                                             ? std::pow(fx.env_l * fx.inv_thresh_lin, fx.slope)
                                             : 1.0f);
                        fx.cur_gain_r = fx.makeup_lin *
                                        (fx.env_r > fx.thresh_lin && fx.slope < 0.0f
                                             ? std::pow(fx.env_r * fx.inv_thresh_lin, fx.slope)
                                             : 1.0f);
                    }
                } else if (fx.kind == BusEffect::Kind::Limiter) {
                    if (fx.env_l > fx.ceiling_lin) {
                        fx.env_l *= fx.block_rel_coeff;
                        if (fx.env_l < fx.ceiling_lin) fx.env_l = fx.ceiling_lin;
                    }
                    if (fx.env_r > fx.ceiling_lin) {
                        fx.env_r *= fx.block_rel_coeff;
                        if (fx.env_r < fx.ceiling_lin) fx.env_r = fx.ceiling_lin;
                    }
                }
            }
            b.input_tap.write(nullptr, n, true);
            b.output_tap.write(nullptr, n, false);
            continue;
        }

        b.input_tap.write(b.buf, n, true);

        // Pre-DSP bus fader (ramped on change).
        if (b.gain != b.target_gain || b.gain != 1.0f) {
            scale_stereo_ramped(b.buf, n, b.gain, b.target_gain);
            b.gain = b.target_gain;
        }

        // Bus dynamics chain (post-fader).
        for (int e = 0; e < b.effect_count; e++) {
            BusEffectState& fx = b.effects[e];
            if (fx.kind == BusEffect::Kind::Compressor) {
                const float* det_buf = b.buf;
                if (fx.use_sidechain) {
                    det_buf = (fx.sidechain_bus > 0 && bus_has_audio_[fx.sidechain_bus]) ? buses_[fx.sidechain_bus].buf
                                                                                       : nullptr;
                }
                apply_compressor_block(b.buf, det_buf, n, fx.linked, fx.fast_attack, fx.thresh_lin, fx.inv_thresh_lin,
                                       fx.slope, fx.makeup_lin, fx.atk_coeff, fx.rel_coeff, fx.atk_sample_coeff,
                                       fx.rel_sample_coeff, fx.env_l, fx.env_r, fx.cur_gain_l, fx.cur_gain_r, true);
            } else if (fx.kind == BusEffect::Kind::Limiter) {
                apply_limiter_block(b.buf, n, fx.linked, fx.ceiling_lin, fx.makeup_lin, fx.rel_coeff, fx.env_l,
                                    fx.env_r);
            } else if (fx.kind == BusEffect::Kind::Distortion) {
                // Same transfer as the source filter, applied once to the bus sum before listener gain.
                const float d = fx.distortion;
                for (int k = 0; k < 2 * n; k++) {
                    const float x = b.buf[k];
                    b.buf[k] = (1 + d) * x / ((1 - d) + 2 * d * std::abs(x));
                }
            } else if (fx.reverb) {
                fx.reverb->process(b.buf, n);
            }
        }

        // Sends, after the effects (ramped; a send ramped down to silence is removed).
        for (int i = 0; i < b.send_count;) {
            const int t = b.send_to[i];
            const float from = b.send_gain[i], to = b.send_target_gain[i];
            Bus& tb = buses_[t];
            if ((from != 0.0f || to != 0.0f) && tb.configured && tb.buf) {
                if (!bus_has_audio_[t]) {
                    std::memset(tb.buf, 0, size_t(n) * 2 * sizeof(float));
                    bus_has_audio_[t] = true;
                }
                mix_stereo_ramped(tb.buf, b.buf, n, from, to);
            }
            b.send_gain[i] = to;
            if (to == 0.0f) {
                remove_send(b, i);
                continue;
            }
            i++;
        }

        // Sum into parent bus or master output (leaving b.buf intact for any downstream sidechain consumer).
        if (b.post_gain != 0.0f || b.target_post_gain != 0.0f) {
            float* dst = out;
            if (b.parent > 0 && b.parent < kMaxBuses && buses_[b.parent].buf) {
                dst = buses_[b.parent].buf;
                if (!bus_has_audio_[b.parent]) {
                    std::memset(dst, 0, size_t(n) * 2 * sizeof(float));
                    bus_has_audio_[b.parent] = true;
                }
            }
            mix_stereo_ramped(dst, b.buf, n, b.post_gain, b.target_post_gain);
        }
        b.output_tap.write(b.buf, n, false, b.post_gain, b.target_post_gain);
        b.post_gain = b.target_post_gain;
    }
}

void apply_output_limiter(float* stereo, int frames, float& attenuation, float release_coeff) {
    constexpr float kLimiterThreshold = 1.0f;  // 0 dBFS
    if (attenuation == 0.f && samples::within_ceiling(stereo, frames * 2)) return;
    for (int i = 0; i < frames; i++) {
        const float a = std::fabs(stereo[2 * i]);
        const float b = std::fabs(stereo[2 * i + 1]);
        if (!std::isfinite(a) || !std::isfinite(b)) {
            stereo[2 * i] = 0.0f;
            stereo[2 * i + 1] = 0.0f;
            continue;
        }
        const float peak = a > b ? a : b;
        if (peak <= kLimiterThreshold && attenuation == 0.0f) continue;
        const float target_atten = peak > kLimiterThreshold ? (1.0f - kLimiterThreshold / peak) : 0.0f;
        if (target_atten > attenuation) {
            attenuation = target_atten;
        } else {
            attenuation = target_atten + (attenuation - target_atten) * release_coeff;
            if (target_atten == 0.0f && attenuation <= 1e-6f) attenuation = 0.0f;
        }
        float g = 1.0f - attenuation;
        // 1 - (1 - 1/peak) loses precision when peak is large; never let the frame exceed the ceiling.
        if (peak * g > kLimiterThreshold) g = kLimiterThreshold / peak;
        stereo[2 * i] *= g;
        stereo[2 * i + 1] *= g;
    }
}

void Mixer::finish_voice(Voice& v) {
    if (v.done) return;
    v.done = true;
    if (v.oneshot) v.src->oneshots_live.fetch_sub(1);
    else v.src->ended_serial.store(v.serial);
}

// Where a voice's clip frame `first_frame` sits on the output timeline: at output frame T
// (fractional). The voice starts with a silent frame before first_frame, so its first output
// sample may come just before T, interpolating up from silence. A sound ending without a loop
// interpolates down to silence the same way, so a sound scheduled at another's exact end sums
// with it to one continuous signal at any rate ratio, and lands sample for sample when the
// rates match.
float Source::effective_pitch() const {
    // Only the authored pitch is limited to 3. Doppler and mixer groups can raise it further.
    return std::isfinite(pitch) ? std::clamp(pitch, 0.0f, 3.0f) * doppler : 0.0f;
}

float Mixer::voice_pitch(const Voice& v) const {
    float p = v.pitch;
    int guard = 0;
    for (int b = v.bus_id; b > 0 && b < kMaxBuses && guard < kMaxBuses; b = buses_[b].parent, guard++)
        p *= buses_[b].pitch;
    return std::isfinite(p) ? std::min(p, kMaxVoicePitch) : 0.0f;
}

double Mixer::start_time(const Voice& v, int64_t now) const {
    if (v.start_at < double(now)) return double(now);
    // At a 1:1 rate the clip's frames sit on output frames: round, so they land exactly.
    if (voice_pitch(v) == 1.0f && v.clip_rate == config_.rate) return std::round(v.start_at);
    return v.start_at;
}

int64_t Mixer::first_output(const Voice& v, int64_t now) const {
    const double t = start_time(v, now);
    constexpr double kInt64MaxD = 9223372036854774784.0;  // largest double strictly < 2^63
    const float pitch = voice_pitch(v);
    const double ratio = double(pitch) * double(v.clip_rate) / double(config_.rate);
    double candidate = 0.0;
    if (ratio <= 0.0) {
        candidate = std::ceil(t);
    } else {
        const double step_back = 1.0 / ratio;
        if (!std::isfinite(step_back) || step_back >= t - double(now)) return now;
        candidate = std::floor(t - step_back) + 1.0;
    }
    if (!std::isfinite(candidate) || candidate >= kInt64MaxD) return INT64_MAX;
    if (candidate <= double(now)) return now;
    return std::max(now, int64_t(candidate));
}

void Mixer::mix_distorted(Voice& first, float* dst, int64_t now, int n, bool routed) {
    float* sum = distortion_buf_.data();
    std::fill_n(sum, size_t(n) * 2, 0.f);
    size_t index = std::exchange(first.src->first_distorted, 0);
    Voice* oldest = &first;
    while (index) {
        auto* voice = order_[index - 1];
        if (voice->seq < oldest->seq) oldest = voice;
        mix_voice(*voice, sum, now, n, int(index - 1) < config_.real_voices, routed);
        index = voice->next_distorted;
    }
    auto& filters = oldest->filters;
    const float d = filters.params.distortion;
    for (int i = 0; i < n; ++i) {
        // AudioRenderer measures (1+d)x / (1-d+2d|x|). Listener volume drives
        // the curve. Its linear factor is already applied after the buses.
        const float listener = i < kRampFrames
            ? master_ + (master_target_ - master_) * (float(i + 1) / float(kRampFrames)) : master_target_;
        auto shape = [d, listener](float x) {
            return (1 + d) * x / ((1 - d) + 2 * d * listener * std::abs(x));
        };
        float l = shape(sum[2 * i]), r = shape(sum[2 * i + 1]);
        filters.process(l, r, true);
        if (zone_ && first.zone_send > 0) {
            zone_buf_[2 * i] += l * first.zone_send;
            zone_buf_[2 * i + 1] += r * first.zone_send;
        }
        dst[2 * i] += l;
        dst[2 * i + 1] += r;
    }
    // A one-shot may end or be stolen. Keep the shared post-filter history
    // on the remaining voices without disturbing their individual input filters.
    if (filters.params.low_after || filters.params.high_after) {
        for (Voice* v = &first; v; v = v->next_distorted ? order_[v->next_distorted - 1] : nullptr) {
            if (filters.params.low_after) {
                v->filters.low1 = filters.low1;
                v->filters.low2 = filters.low2;
            }
            if (filters.params.high_after) v->filters.high = filters.high;
        }
    }
}

void Mixer::note_underrun(const Voice& v, int64_t now, int64_t missing_before, float volume, bool routed) {
    stats_.underruns++;
    if (!config_.trace_underruns || underrun_records_.size() >= kMaxUnderrunRecords) return;

    // volume already includes bus input scale and mute/virtualization. Unlike the priority
    // estimate, the direct path includes post-faders even on buses with sends or sidechains.
    float gain = volume * master_target_;
    int id = routed ? v.bus_id : 0;
    for (int i = 0; i < kMaxBuses && id > 0 && id < kMaxBuses && buses_[id].buf; ++i) {
        const Bus& b = buses_[id];
        gain *= b.target_gain * b.target_post_gain;
        id = b.parent;
    }
    const Stream& st = *v.stream;
    underrun_records_.push_back({now, v.seq, v.record, v.seek, v.last_resync_dsp, v.resync_available,
                                 st.first_frame(), v.cur_index,
                                 v.missing - missing_before, v.missing, st.available(), st.capacity(),
                                 v.clip_rate, v.bus_id, gain, st.owner(), v.mixer_fills});
}

void Mixer::mix_voice(Voice& v, float* dst, int64_t now, int n, bool audible, bool routed) {
    const int64_t k0 = v.started ? now : first_output(v, now);
    if (k0 >= now + n) return;
    const int s = int(k0 - now);
    int e = n;
    bool ends_here = false;
    if (v.end_at < now + n) {
        const int64_t rel_end = std::clamp<int64_t>(v.end_at - now, int64_t(s), int64_t(n));
        e = int(rel_end);
        ends_here = true;
    }
    Stream& st = *v.stream;
    const bool loop = st.loop.load();
    const float pitch = voice_pitch(v);
    const double ratio = double(pitch) * double(v.clip_rate) / double(config_.rate);
    const uint64_t step = uint64_t(std::llround(ratio * 4294967296.0));
    // Where the resampler starts: before the first frame (a silent one) at a fraction.
    double start_pos = 0;
    if (!v.primed) {
        const double t = v.started ? double(k0) : start_time(v, now);
        start_pos = std::max(0.0, (double(k0) - t) * ratio + 1.0 + v.catch_up_frac);
    }
    // Input frames this block needs at most: what the resampler steps over, plus next.
    uint64_t need = v.primed ? ((uint64_t(v.frac) + step * uint64_t(e - s)) >> 32) + 2
                             : uint64_t(start_pos + ratio * double(e - s)) + 2;
    if (!loop) {
        const int64_t left = v.length - (v.primed ? v.cur_index + 2 : v.first_frame);
        need = std::min<uint64_t>(need, uint64_t(std::max<int64_t>(0, left)));
    }
    // A stream that is behind doesn't hold the voice: its cursor keeps time with the DSP clock
    // (silence for what is missing, dropped when it arrives), so scheduled joins still land.
    const int64_t missing_before = v.missing;
    if (!v.started) {
        v.started = true;
        stats_.voices_started++;
        constexpr double kInt64MaxD = 9223372036854774784.0;
        const double raw_delay = std::floor(double(k0) - v.due);
        const int64_t delay = !std::isfinite(raw_delay) || raw_delay <= 0.0
                                  ? 0
                                  : (raw_delay >= kInt64MaxD ? INT64_MAX : int64_t(raw_delay));
        frame_starts_.fetch_add(1, std::memory_order_relaxed);
        for (int64_t m = frame_delay_max_.load(std::memory_order_relaxed);
             delay > m && !frame_delay_max_.compare_exchange_weak(m, delay, std::memory_order_relaxed);) {
        }
        if (delay > stats_.start_delay_max.load(std::memory_order_relaxed)) stats_.start_delay_max.store(delay);
        if (v.record) {
            const uint32_t i = v.record - 1;
            if (i < kMaxStartRecords) start_sounded_[i / 32].fetch_or(1u << (i % 32), std::memory_order_release);
            const uint32_t h = start_head_.load(std::memory_order_relaxed);
            if (h - start_tail_.load(std::memory_order_acquire) < kStartRing) {
                start_ring_[h % kStartRing] = StartDelay{v.record, delay, st.clip()->codec()};
                start_head_.store(h + 1, std::memory_order_release);
            } else {
                start_lost_.fetch_add(1, std::memory_order_relaxed);  // full: never waited for (start_delays_lost)
            }
        }
    }

    const bool bus_silent = voice_bus_silent(v, routed);
    const float own_vol = (v.mute || !audible)
                              ? 0.0f
                              : (routed ? combine_voice_gain(v.volume, v.scale * v.bus_input_scale, 1.0f)
                                        : combine_voice_gain(v.volume, v.scale, std::max(master_, master_target_)));
    const float vol = bus_silent ? 0.0f : own_vol;
    const StereoGains target{vol * v.pan.ll, vol * v.pan.lr, vol * v.pan.rl, vol * v.pan.rr};
    const StereoGains from = v.gains_set ? v.gains : target;
    const bool ramp = from.ll != target.ll || from.lr != target.lr || from.rl != target.rl || from.rr != target.rr;
    const bool crossfeed = from.lr != 0 || from.rl != 0 || target.lr != 0 || target.rl != 0;
    v.gains = target;
    v.gains_set = true;

    // Pitch <= 0 pauses playback progression and emits silence (reverse playback is not supported)
    // rather than holding and repeating the last sample as DC; scheduled ends still apply.
    if (ratio <= 0.0) {
        if (ends_here) finish_voice(v);
        return;
    }

    // Virtual (past real_voices) or sustained silent (mute / zero-volume) voice that has already ramped
    // silent: advance its cursor on the DSP clock in O(1) without touching the stream ring or running
    // SVF filters on zeros, and mark resync_stream so returning to audible seeks the decoder.
    // Worker-backed voices that started audible wait kSilentVirtualBlocks (~85 ms) of continuous silence
    // before virtualizing so brief mutes resume without reseek latency; voices that started silent
    // (PlayOnAwake at volume 0 or muted) virtualize immediately and never decode while silent.
    // Short non-looping voices muted solely by a silent bus stay unvirtualized so brief bus mutes never
    // eat their body behind async worker reseek latency when the bus unmutes.
    // Frame-driven runs keep the exact sample-pull path for bit-identical deterministic output.
    const bool bus_virt_silent =
        bus_silent && (st.loop.load(std::memory_order_relaxed) ||
                       (v.clip_rate > 0 && v.length >= int64_t(v.clip_rate) * kLongOneShotCatchUpSeconds));
    const bool zero_gain_steady = !ramp && (v.mute || own_vol == 0.0f || bus_virt_silent);
    if (!audible) {
        // Past real_voices: already virtualized by !audible; preserve silent_blocks across virtual spans.
    } else if (zero_gain_steady) {
        if (!v.started_silent && v.silent_blocks < Voice::kSilentVirtualBlocks) v.silent_blocks++;
    } else {
        v.started_silent = false;
        v.silent_blocks = 0;
    }
    const bool silent_virtual =
        zero_gain_steady && (v.mixer_fills || v.started_silent || v.silent_blocks >= Voice::kSilentVirtualBlocks);
    const bool fast_silent = !config_.frame_driven && !ramp && (!audible || silent_virtual);
    if (fast_silent) {
        // The cursor advances without processing input. Discard the previous
        // segment's filter state once. A pause leaves the cursor and state intact.
        if (!v.resync_stream && v.filters.eq) v.filters.eq->clear_history();
        if (!v.mixer_fills) st.virtual_paused.store(true, std::memory_order_relaxed);
        const bool loop_now = st.loop.load(std::memory_order_relaxed);
        if (!v.primed) {
            v.primed = true;
            v.cur[0] = v.cur[1] = 0;
            v.next[0] = v.next[1] = 0;
            v.next_wrapped = false;
            const double whole = std::floor(start_pos);
            v.frac = uint32_t(std::min(4294967295.0, (start_pos - whole) * 4294967296.0));
            // Match the normal resampler's priming (cur_index starts at first_frame - 1 and advances
            // `whole` times) so scheduled fractional starts with whole == 0 never drift +1 sample.
            v.cur_index = v.first_frame - 1 + int64_t(whole);
        }
        const uint64_t total_acc = uint64_t(v.frac) + step * uint64_t(e - s);
        v.frac = uint32_t(total_acc);
        v.cur_index += int64_t(total_acc >> 32);
        v.resync_stream = true;
        if (v.length <= 0) {
            finish_voice(v);
        } else if (v.cur_index >= v.length) {
            if (!loop_now) finish_voice(v);
            else v.cur_index %= v.length;
        }
        if (!v.done && ends_here) finish_voice(v);
        return;
    }

    if (v.resync_stream) {
        v.resync_stream = false;
        if (v.mixer_fills) {
            const bool pre_zero = v.cur_index < 0;
            if (!st.seek_mixer(pre_zero ? 0 : v.cur_index)) {
                finish_voice(v);
                return;
            }
            v.chunk_pos = v.chunk_len = 0;
            v.missing = 0;
            v.held_valid = false;
            v.next_wrapped = false;
            st.fill();
            if (pre_zero) {
                v.cur[0] = v.cur[1] = 0;
                if (!v.pull(v.next) && st.drained()) {
                    finish_voice(v);
                    return;
                }
            } else {
                if (!v.pull(v.cur) && st.drained()) {
                    finish_voice(v);
                    return;
                }
                if (!v.pull(v.next)) {
                    v.next[0] = v.next[1] = 0;
                } else {
                    v.next_wrapped = (v.cur_index + 1 >= v.length) && loop;
                }
            }
            v.primed = true;
        } else {
            if (v.length <= 0 || ends_here) {
                finish_voice(v);
                return;
            }
            // Advance cursor across this silent promotion handoff block so elapsed DSP time and
            // fractional phase stay exact once the worker finishes reseeking.
            const uint64_t total_acc = uint64_t(v.frac) + step * uint64_t(e - s);
            v.frac = uint32_t(total_acc);
            int64_t target = v.cur_index + int64_t(total_acc >> 32);
            if (target < 0) {
                target = 0;
                v.frac = 0;
            }
            if (target >= v.length) {
                if (!loop) {
                    finish_voice(v);
                    return;
                }
                target %= v.length;
            }
            const bool initial_wakeup = st.prefill_skipped();
            if (!initial_wakeup && in_flight_reseeks_ + reseeks_started_ >= kMaxConcurrentReseeks) {
                // Cap concurrent worker reseeks so simultaneous promotions cannot flood workers;
                // hold this voice's real slot and advance virtually until a reseek slot opens.
                v.cur_index = target;
                v.resync_stream = true;
                v.gains = from;
                st.virtual_paused.store(true, std::memory_order_relaxed);
                return;
            }
            // Worker-backed stream advanced virtually without reading its ring: request a lock-free
            // re-seek on the owning worker and track elapsed DSP time while waiting (unprimed).
            v.first_frame = target;
            v.cur_index = target;
            v.cur[0] = v.cur[1] = 0;
            v.next[0] = v.next[1] = 0;
            v.catch_up_frac = double(v.frac) * (1.0 / 4294967296.0);
            v.chunk_pos = v.chunk_len = 0;
            v.missing = 0;
            v.held_valid = false;
            v.next_wrapped = false;
            v.primed = false;
            v.resync_pending = true;
            v.resync_retries = 0;
            v.gains = from;  // emitted silence this block; keep prior gain so resumption ramps smoothly
            if (!initial_wakeup) reseeks_started_++;
            st.request_reseek(target, 0, uint32_t(total_acc >> 32));
            wake_reseek(st.owner());
            return;
        }
    }

    bool ring_dry = false;
    if (!config_.frame_driven && !ramp && !v.mixer_fills && (v.mute || vol == 0.0f)) {
        const bool loop_now = st.loop.load(std::memory_order_relaxed);
        if (!v.primed) {
            v.primed = true;
            v.cur[0] = v.cur[1] = 0;
            v.cur_index = v.first_frame - 1;
            v.next_wrapped = false;
            if (!v.pull(v.next, ring_dry) && st.drained()) {
                finish_voice(v);
                return;
            }
            const double whole = std::floor(start_pos);
            v.frac = uint32_t(std::min(4294967295.0, (start_pos - whole) * 4294967296.0));
            for (int64_t k = int64_t(whole); k > 0; k--) {
                if (ring_dry && !v.held_valid) {
                    if (!v.advance_underrun_fast(uint64_t(k), loop_now)) {
                        finish_voice(v);
                        return;
                    }
                    v.cur[0] = v.cur[1] = 0;
                    v.next[0] = v.next[1] = 0;
                    break;
                }
                if (!v.advance(loop_now, ring_dry)) {
                    finish_voice(v);
                    return;
                }
            }
        }
        const uint64_t total_acc = uint64_t(v.frac) + step * uint64_t(e - s);
        v.frac = uint32_t(total_acc);
        for (uint64_t k = total_acc >> 32; k > 0; k--) {
            if (ring_dry && !v.held_valid) {
                if (!v.advance_underrun_fast(k, loop_now)) finish_voice(v);
                v.cur[0] = v.cur[1] = 0;
                v.next[0] = v.next[1] = 0;
                break;
            }
            if (!v.advance(loop_now, ring_dry)) {
                finish_voice(v);
                break;
            }
        }
        if (v.missing > missing_before) {
            if (st.drained()) finish_voice(v);
            else note_underrun(v, now, missing_before, vol, routed);
        }
        if (!v.done && ends_here) finish_voice(v);
        return;
    }

    if (v.mixer_fills && v.buffered() < need) st.fill();

    if (!v.primed) {
        v.primed = true;
        v.cur[0] = v.cur[1] = 0;
        v.cur_index = v.first_frame - 1;
        v.next_wrapped = false;
        if (!v.pull(v.next, ring_dry) && st.drained()) {
            finish_voice(v);
            return;
        }
        const double whole = std::floor(start_pos);
        v.frac = uint32_t(std::min(4294967295.0, (start_pos - whole) * 4294967296.0));
        for (int64_t k = int64_t(whole); k > 0; k--) {
            if (ring_dry && !v.held_valid && v.cur[0] == 0.0f && v.cur[1] == 0.0f && v.next[0] == 0.0f &&
                v.next[1] == 0.0f) {
                if (!v.advance_underrun_fast(uint64_t(k), loop)) {
                    finish_voice(v);
                    return;
                }
                break;
            }
            if (!v.advance(loop, ring_dry)) {
                finish_voice(v);
                return;
            }
        }
    }

    const bool loop_now = st.loop.load(std::memory_order_relaxed);
    if (v.next_wrapped && !loop_now) {
        // Loop turned off with the next pass's first frame already fetched: interpolate
        // toward silence instead, and keep that frame in case the loop comes back on.
        v.held[0] = v.next[0];
        v.held[1] = v.next[1];
        v.held_valid = true;
        v.next[0] = v.next[1] = 0;
        v.next_wrapped = false;
    }
    const bool has_filters = v.filters.eq.has_value() ||
                             (v.filters.params.low_hz > 0.0f && !v.filters.params.low_after) ||
                             (v.filters.params.high_hz > 0.0f && !v.filters.params.high_after);
    const int ramp_end = ramp ? std::min(e, s + kRampFrames) : s;
    // A deferred clip can open as mono after being panned as stereo. The mono
    // kernels only apply diagonal gains, so keep crossfeed on the scalar path.
    const bool bulk = !has_filters && (v.channels == 2 || (v.channels == 1 && !crossfeed));
    for (int i = s; i < e; ++i) {
        // Keep the general cursor for ramps, downmix, filter history, underruns
        // and loop edges. Resume contiguous mixing immediately after a ramp.
        if (bulk && i >= ramp_end && !ring_dry && !v.held_valid && !v.missing && e - i >= 4 &&
            v.cur_index + 2 < v.length) {
            if (v.chunk_pos == v.chunk_len) v.refill_chunk();
            const int avail = int(std::min<int64_t>(v.chunk_len - v.chunk_pos, v.length - 2 - v.cur_index));
            // Both endpoints must still be available AFTER advancing. Bound
            // the phase before multiplying so even an extreme step is safe.
            const uint64_t limit = (uint64_t(avail + 1) << 32) - 1 - v.frac;
            // Capping the run at 2^16 bounds step * count below 2^57
            // once step is known to fit this chunk (at most 256 frames).
            int count = std::min(e - i, 65536);
            if (step == (1ull << 32)) count = std::min(count, avail);
            else if (step > limit) count = 0;
            else if (step * uint64_t(count) > limit) count = int(limit / step);
            if (count >= 4) {
                const int ch = v.channels;
                float* x = v.chunk + 4 + (v.chunk_pos - 2) * ch;
                x[0] = v.cur[0];
                x[ch] = v.next[0];
                if (ch == 2) {
                    x[1] = v.cur[1];
                    x[3] = v.next[1];
                }
                float* out = dst + 2 * i;
                if (step == (1ull << 32) && !v.frac) {
                    if (ch == 1) samples::mix_1to1_mono(out, x, count, target.ll, target.rr);
                    else if (crossfeed) samples::mix_spatial_stereo(out, x, count, target);
                    else samples::mix_1to1_stereo(out, x, count, target.ll, target.rr);
                } else if (ch == 1) {
                    samples::mix_linear<1, false>(out, x, count, v.frac, step, target);
                } else if (crossfeed) {
                    samples::mix_linear<2, true>(out, x, count, v.frac, step, target);
                } else {
                    samples::mix_linear<2, false>(out, x, count, v.frac, step, target);
                }
                const uint64_t phase = v.frac + step * uint64_t(count);
                const int consumed = int(phase >> 32);
                v.frac = uint32_t(phase);
                v.cur_index += consumed;
                v.chunk_pos += consumed;
                const float* tail = x + ch * consumed;
                v.cur[0] = tail[0];
                v.cur[1] = tail[ch - 1];
                v.next[0] = tail[ch];
                v.next[1] = tail[2 * ch - 1];
                i += count - 1;
                continue;
            }
        }
        if (!has_filters && ring_dry && !v.held_valid && v.cur[0] == 0.0f && v.cur[1] == 0.0f &&
            v.next[0] == 0.0f && v.next[1] == 0.0f) {
            const uint64_t total_acc = uint64_t(v.frac) + step * uint64_t(e - i);
            v.frac = uint32_t(total_acc);
            if (!v.advance_underrun_fast(total_acc >> 32, loop_now)) finish_voice(v);
            break;
        }
        const float f = float(v.frac) * (1.0f / 4294967296.0f);
        float l = v.cur[0] + (v.next[0] - v.cur[0]) * f;
        float r = v.cur[1] + (v.next[1] - v.cur[1]) * f;
        if (has_filters) v.filters.process(l, r);
        StereoGains gains = target;
        if (i < ramp_end) {
            const float t = float(i - s + 1) / float(kRampFrames);
            gains.ll = from.ll + (target.ll - from.ll) * t;
            gains.lr = from.lr + (target.lr - from.lr) * t;
            gains.rl = from.rl + (target.rl - from.rl) * t;
            gains.rr = from.rr + (target.rr - from.rr) * t;
        }
        if (crossfeed) {
            dst[2 * i] += l * gains.ll + r * gains.lr;
            dst[2 * i + 1] += l * gains.rl + r * gains.rr;
        } else {
            dst[2 * i] += l * gains.ll;
            dst[2 * i + 1] += r * gains.rr;
        }
        const uint64_t acc = uint64_t(v.frac) + step;
        v.frac = uint32_t(acc);
        for (uint64_t k = acc >> 32; k > 0; k--)
            if (!v.advance(loop_now, ring_dry)) {
                finish_voice(v);
                break;
            }
        if (v.done) break;
    }
    if (v.missing > missing_before) {
        // Behind: an underrun, unless the stream will never give more (a read or decode error, or the end of a
        // sound that doesn't loop): then the voice ends, rather than play silence for ever while it loops.
        if (st.drained()) finish_voice(v);
        else note_underrun(v, now, missing_before, vol, routed);
    }
    if (ends_here) finish_voice(v);
}

bool Mixer::open_on_worker(Stream& s, bool from_memory, OpenTimes::Opener opener) {
    if (s.cancelled.load() || s.released.load() || s.settled()) return false;
    OpenTimes t;
    t.clip = s.clip().get();
    t.frame = s.requested_frame();
    t.worker = true;
    t.opener = opener;
    const Stream::CatchUpClock catch_up{clock_.load(std::memory_order_acquire), config_.rate, config_.block,
                                        bus_pitch_gen_.load(std::memory_order_acquire)};
    const bool zero_prefill =
        s.skip_prefill.load(std::memory_order_acquire) && s.virtual_paused.load(std::memory_order_acquire);
    const size_t cap = zero_prefill ? size_t(config_.block) : capacity_for(*s.clip(), false);
    const size_t want_prefill = zero_prefill ? 0 : prefill();
    const double t0 = now_seconds();
    const Stream::Opening r = s.open(cap, want_prefill, &t, from_memory,
                                     capacity_for(*s.clip(), true), /*publish_opened=*/true, &catch_up);
    worker_ns_.fetch_add(int64_t((now_seconds() - t0) * 1e9));
    if (r == Stream::Opening::NeedsFile) return false;  // its open goes on later, reading the file
    worker_opens_.fetch_add(1);
    if (open_hook_) open_hook_(t);
    return true;
}

bool Mixer::open_prewarm_on_worker(Stream& s, bool from_memory, OpenTimes::Opener opener) {
    if (s.cancelled.load() || s.released.load() || s.settled()) return false;
    if (!s.try_transition_prewarm(Stream::PrewarmState::Queued, Stream::PrewarmState::Opening))
        return false;  // claimed concurrently by Play()
    if (s.cancelled.load() || s.released.load()) {
        s.set_prewarm_state(Stream::PrewarmState::Live);
        return false;
    }
    OpenTimes t;
    t.clip = s.clip().get();
    t.frame = s.requested_frame();
    t.worker = true;
    t.opener = opener;
    const double t0 = now_seconds();
    const Stream::Opening r = s.open(prefill(), prefill(), &t, from_memory, capacity_for(*s.clip(), true),
                                     /*publish_opened=*/false, nullptr);
    worker_ns_.fetch_add(int64_t((now_seconds() - t0) * 1e9));
    if (r == Stream::Opening::NeedsFile) {
        if (!s.try_transition_prewarm(Stream::PrewarmState::Opening, Stream::PrewarmState::Queued)) {
            s.expand_ring(capacity_for(*s.clip(), s.mixer_decodable_snapshot()));
            s.set_prewarm_state(Stream::PrewarmState::Live);
        }
        return false;
    }
    if (r == Stream::Opening::Failed) {
        s.set_prewarm_state(Stream::PrewarmState::Live);
        worker_opens_.fetch_add(1);
        if (open_hook_) open_hook_(t);
        return true;
    }
    if (s.try_transition_prewarm(Stream::PrewarmState::Opening, Stream::PrewarmState::Ready)) {
        s.publish_opened();
    } else {
        // Main thread claimed it mid-open (Opening -> Claiming): expand ring exclusively before publishing kOpened.
        s.expand_ring(capacity_for(*s.clip(), s.mixer_decodable_snapshot()));
        s.set_prewarm_state(Stream::PrewarmState::Live);
        s.publish_opened();
    }
    worker_opens_.fetch_add(1);
    if (open_hook_) open_hook_(t);
    return true;
}

// Under streams_mutex_: moves out of streams_ the streams `who` owns that nothing else holds (no source, voice or worker
// list) and that have no report waiting for collect(). The caller drops them after unlocking, on its own thread. Only
// streams_ can hand out a new reference and it is locked, so a count of one can't go back up meanwhile.
void Mixer::take_unreferenced_locked(Stream::Owner who, std::vector<std::shared_ptr<Stream>>& dead) {
    size_t w = 0;
    for (size_t r = 0; r < streams_.size(); ++r) {
        std::shared_ptr<Stream>& s = streams_[r];
        if (s.use_count() == 1 && s->owner() == who && !s->has_report()) {
            dead.push_back(std::move(s));
        } else {
            if (w != r) streams_[w] = std::move(s);
            ++w;
        }
    }
    streams_.resize(w);
}

void Mixer::mem_worker_main() {
    WorkerThreadLogs worker_logs;
    std::vector<std::shared_ptr<Stream>> fast_opening, opening, reseeking, prewarming;
    std::vector<std::pair<double, std::shared_ptr<Stream>>> low_fills, healthy_fills;
    std::vector<std::shared_ptr<Stream>> dead;
    fast_opening.reserve(16);
    opening.reserve(32);
    reseeking.reserve(16);
    prewarming.reserve(16);
    low_fills.reserve(32);
    healthy_fills.reserve(32);
    dead.reserve(32);
    auto by_held = [](const auto& a, const auto& b) { return a.first < b.first; };
    auto buffered_seconds = [](const Stream& s) -> double {
        const int rate = s.clip() ? s.clip()->rate() : 0;
        return double(s.available()) / double(std::max(1, rate));
    };
    auto worker_fill_limit = [](const Stream& s) -> int64_t {
        if (s.decoded_upgraded()) return kWorkerFillFrames;
        const Codec c = s.clip()->codec();
        return (c == Codec::Vorbis || c == Codec::IMAADPCM) ? kCompressedWorkerFillFrames : kWorkerFillFrames;
    };
    while (!quit_.load()) {
        fast_opening.clear();
        opening.clear();
        reseeking.clear();
        prewarming.clear();
        low_fills.clear();
        healthy_fills.clear();
        mem_open_pending_.store(false, std::memory_order_relaxed);
        {
            std::lock_guard<platform::Mutex> lock(streams_mutex_);
            take_unreferenced_locked(Stream::Owner::MemWorker, dead);
            for (const auto& s : streams_) {
                if (s.use_count() <= 1 || s->released.load()) continue;
                if (s->owner() != Stream::Owner::MemWorker) continue;
                const Stream::PrewarmState ps = s->prewarm_state();
                if (s->needs_reseek()) {
                    if (!s->cancelled.load() && !s->virtual_paused.load(std::memory_order_relaxed)) {
                        if (s->prefill_skipped()) opening.push_back(s);
                        else reseeking.push_back(s);
                    }
                } else if (!s->settled()) {
                    if (s->cancelled.load()) continue;
                    if (ps == Stream::PrewarmState::Live) {
                        if (s->clip()->ready() && s->clip()->mixer_decodable()) fast_opening.push_back(s);
                        else opening.push_back(s);
                    } else if (ps == Stream::PrewarmState::Queued) {
                        prewarming.push_back(s);
                    }
                } else if (ps == Stream::PrewarmState::Live && s->streamer_filled() &&
                           !s->virtual_paused.load(std::memory_order_relaxed) && !s->prefill_skipped() &&
                           s->wants_fill()) {
                    (s->low() ? low_fills : healthy_fills).emplace_back(buffered_seconds(*s), s);
                }
            }
        }
        mem_low_.store(!low_fills.empty(), std::memory_order_release);
        dead.clear();  // frees their decoders and rings here, outside the lock
        if ((!fast_opening.empty() || !opening.empty()) &&
            has_mem_worker_open_hook_.load(std::memory_order_relaxed)) {
            std::function<void()> hook;
            {
                std::lock_guard<platform::Mutex> lock(test_hook_mutex_);
                hook = mem_worker_open_hook_;
            }
            if (hook) hook();
        }
        size_t done = 0;
        // Priority 0: Open ready mixer_decodable() streams (resident PCM / decoded-once) first with no
        // per-pass cap: each takes microseconds and never runs compressed decoding, so they never stall
        // behind Vorbis low_fills (e.g. deferred DecompressOnLoad clips that just finished reading).
        for (const auto& s : fast_opening) {
            if (s->cancelled.load() || s->released.load() || s->settled()) continue;
            s->note_worker(Stream::Owner::MemWorker);
            if (open_on_worker(*s, true, OpenTimes::Opener::MemWorker)) done++;
        }
        // Priority 1: Always top up low actively playing streams (< half ring, capped at 0.5 s) FIRST
        // so playing voices never underrun behind open bursts or virtual-to-real reseeks.
        bool mem_low = false;
        std::sort(low_fills.begin(), low_fills.end(), by_held);
        for (const auto& w : low_fills) {
            if (w.second->released.load() || w.second->virtual_paused.load(std::memory_order_relaxed)) continue;
            w.second->note_worker(Stream::Owner::MemWorker);
            const size_t got = w.second->fill(worker_fill_limit(*w.second));
            mem_low = mem_low || w.second->low();
            if (got > 0) {
                done += got;
                platform::yield_thread();
            }
        }
        mem_low_.store(mem_low, std::memory_order_release);
        // Priority 2: Open newly played live streams and first-audible prefill-skipped wakeups (at most 2
        // per pass so long open bursts re-check low_fills promptly, while never waiting behind reseeks or
        // healthy refills).
        constexpr int kMaxMemOpensPerPass = 2;
        int opened_this_pass = 0;
        bool more_ready_opens = false;
        for (const auto& s : opening) {
            if (s->cancelled.load() || s->released.load()) continue;
            if (s->needs_reseek()) {
                if (s->virtual_paused.load(std::memory_order_relaxed)) continue;
                if (opened_this_pass >= kMaxMemOpensPerPass) {
                    more_ready_opens = true;
                    break;
                }
                s->note_worker(Stream::Owner::MemWorker);
                if (s->reseek_on_worker(prefill(), capacity_for(*s->clip(), s->mixer_decodable_snapshot()))) {
                    done++;
                    opened_this_pass++;
                    platform::yield_thread();
                }
                continue;
            }
            if (s->settled()) continue;
            const std::shared_ptr<const ClipAudio>& clip = s->clip();
            const ClipAudio::State state = clip->state();
            if (state == ClipAudio::State::Pending && loader_running_) {
                load_clip(clip, LoadPriority::Urgent, s.get());  // the loader reads it; mem_worker_ opens it once ready
                continue;
            }
            if (opened_this_pass >= kMaxMemOpensPerPass) {
                more_ready_opens = true;
                break;
            }
            if (state == ClipAudio::State::Failed || state == ClipAudio::State::Pending) {
                s->fail();
                done++;
                opened_this_pass++;
                continue;
            }
            s->note_worker(Stream::Owner::MemWorker);
            if (open_on_worker(*s, true, OpenTimes::Opener::MemWorker)) {
                done++;
                opened_this_pass++;
                platform::yield_thread();
            }
        }
        if (more_ready_opens) mem_open_pending_.store(true, std::memory_order_release);
        // Priority 3: Virtual-to-real reseeks LAST among live work, capped to at most 1 per pass and
        // skipped when more ready live opens are queued so reseeks never starve fills or new SFX.
        if (!more_ready_opens && !reseeking.empty()) {
            for (const auto& s : reseeking) {
                if (s->cancelled.load() || s->released.load() ||
                    s->virtual_paused.load(std::memory_order_relaxed) || !s->needs_reseek())
                    continue;
                s->note_worker(Stream::Owner::MemWorker);
                if (s->reseek_on_worker(prefill(), capacity_for(*s->clip(), s->mixer_decodable_snapshot()))) {
                    done++;
                    platform::yield_thread();
                }
                break;
            }
        }
        // Priority 4: Healthy top-ups (skip when more ready live opens are queued; break on new work).
        if (!more_ready_opens) {
            std::sort(healthy_fills.begin(), healthy_fills.end(), by_held);
            for (const auto& w : healthy_fills) {
                if (w.second->released.load() || w.second->virtual_paused.load(std::memory_order_relaxed)) continue;
                if (!w.second->low() && mem_open_pending_.load(std::memory_order_acquire)) break;
                w.second->note_worker(Stream::Owner::MemWorker);
                const size_t got = w.second->fill(worker_fill_limit(*w.second));
                if (got > 0) {
                    done += got;
                    // Cooperatively yield between worker decode chunks so equal-priority workers
                    // (radical_audio_stream, radical_audio_load) sharing Core 2 on Vita's FIFO scheduler
                    // never starve or convoy Core 0 on __malloc_lock during multi-voice decode bursts.
                    platform::yield_thread();
                }
            }
        }
        if (fast_opening.empty() && opening.empty() && reseeking.empty() && low_fills.empty() &&
            healthy_fills.empty() && !prewarming.empty() &&
            !mem_open_pending_.load(std::memory_order_relaxed)) {
            for (const auto& s : prewarming) {
                if (s->cancelled.load() || s->released.load() || s->settled()) continue;
                const std::shared_ptr<const ClipAudio>& clip = s->clip();
                const ClipAudio::State state = clip->state();
                if (state == ClipAudio::State::Pending && loader_running_) {
                    load_clip(clip, LoadPriority::Background, s.get());
                    continue;
                }
                if (state == ClipAudio::State::Failed || state == ClipAudio::State::Pending) {
                    s->fail();
                    s->set_prewarm_state(Stream::PrewarmState::Live);
                    done++;
                    break;
                }
                s->note_worker(Stream::Owner::MemWorker);
                if (open_prewarm_on_worker(*s, true, OpenTimes::Opener::MemWorker)) {
                    done++;
                    platform::yield_thread();
                }
                break;
            }
        }
        // Work queued since the scan above was notified, and the notify is kept: the wait then returns at once.
        const int idle_ms = config_.worker_idle_ms > 0 ? config_.worker_idle_ms : kWorkerIdleMs;
        if (done == 0 && !quit_.load()) mem_wake_.wait_for(idle_ms * 1e-3);
    }
}

void Mixer::streamer_main() {
    WorkerThreadLogs worker_logs;
    // The streams to top up, with what each held when looked at: older ones below half, new ones (not topped up since
    // they opened), and the older ones at half or more.
    std::vector<std::pair<size_t, std::shared_ptr<Stream>>> urgent, fresh, rest;
    std::vector<std::shared_ptr<Stream>> opening, reseeking, prewarming, cached, dead;
    urgent.reserve(32);
    fresh.reserve(32);
    rest.reserve(32);
    opening.reserve(32);
    reseeking.reserve(16);
    prewarming.reserve(16);
    cached.reserve(32);
    dead.reserve(32);
    int opens_held = 0;  // passes an open waited for critically low playing streams
    // Streams whose first part is in memory open before anything else: such an open reads no file (from memory: one
    // that finds its first part isn't all there stops short of the file, and opens later as any other), and its voice
    // starts at the next block. They are looked for at each pass and, when a Play or loader made one (cached_pending_),
    // before each top-up, so one waits for at most the read in progress.
    auto run_scan_hook = [&](bool cached_scan) {
        if (!has_streamer_scan_hook_.load(std::memory_order_relaxed)) return;
        std::function<void(bool)> hook;
        {
            std::lock_guard<platform::Mutex> lock(test_hook_mutex_);
            hook = streamer_scan_hook_;
        }
        if (hook) hook(cached_scan);
    };
    auto open_cached = [&]() -> size_t {
        cached.clear();
        run_scan_hook(true);
        {
            std::lock_guard<platform::Mutex> lock(streams_mutex_);
            for (const auto& s : streams_)
                if (s.use_count() > 1 && !s->released.load() && !s->settled() && !s->cancelled.load() &&
                    s->owner() == Stream::Owner::Streamer && s->prewarm_state() == Stream::PrewarmState::Live &&
                    !s->needs_file() && s->clip()->start_cached(s->requested_frame(), prefill()))
                    cached.push_back(s);
        }
        size_t opened = 0;
        for (const auto& s : cached) {
            if (s->cancelled.load() || s->released.load() || s->settled()) continue;
            s->note_worker(Stream::Owner::Streamer);
            const bool did_open = open_on_worker(*s, true, OpenTimes::Opener::Streamer);
            if (did_open) opened++;
            // Yield after both completed opens and partial memory-only opens that hit NeedsFile
            // (which already built the decoder and decoded read-ahead frames).
            if (did_open || s->needs_file()) platform::yield_thread();
        }
        return opened;
    };
    auto by_held = [](const auto& a, const auto& b) { return a.first < b.first; };
    auto worker_fill_limit = [](const Stream& s) -> int64_t {
        if (s.decoded_upgraded()) return kWorkerFillFrames;
        const Codec c = s.clip()->codec();
        return (c == Codec::Vorbis || c == Codec::IMAADPCM) ? kCompressedWorkerFillFrames : kWorkerFillFrames;
    };
    auto other_stream_needs_service = [&](const Stream& current) {
        // A live open may have completed or another ring drained while this worker was
        // seeking. The earlier scan and wake flag alone can't describe current demand.
        std::lock_guard<platform::Mutex> lock(streams_mutex_);
        for (const auto& s : streams_) {
            if (s.get() == &current || s->owner() != Stream::Owner::Streamer ||
                s->prewarm_state() != Stream::PrewarmState::Live || s->cancelled.load() || s->released.load())
                continue;
            if (!s->settled()) return true;
            if (!s->virtual_paused.load(std::memory_order_relaxed) && !s->prefill_skipped() &&
                s->streamer_filled() && s->critical())
                return true;
        }
        return false;
    };
    auto reseek = [&](Stream& s, int& bonus_chunks) {
        // Publish the normal prefill immediately. Catch-up can spend most of it before the first
        // resumed pull, and this stream wasn't in the scan's fill lists. Give it a bounded lead
        // before the next seek or healthy refill. Keep yielding between compressed chunks.
        const uint32_t block = s.resume_block();
        s.note_worker(Stream::Owner::Streamer);
        if (!s.reseek_on_worker(prefill(), capacity_for(*s.clip(), s.mixer_decodable_snapshot()))) return false;
        platform::yield_thread();
        if (!block || s.mixer_decodable_snapshot() || worker_fill_limit(s) != kCompressedWorkerFillFrames) return true;
        // Allow two blocks for a moving seek target, four for playback, and both interpolation endpoints.
        const uint64_t goal = uint64_t(block) * 6 + 2;
        while (bonus_chunks > 0) {
            if (quit_.load() || cached_pending_.load() || s.cancelled.load() || s.released.load() ||
                s.virtual_paused.load(std::memory_order_relaxed) || !s.wants_fill() || s.available() >= goal ||
                other_stream_needs_service(s))
                break;
            --bonus_chunks;
            if (!s.fill(kCompressedWorkerFillFrames)) break;
            s.topped_up = true;
            platform::yield_thread();
        }
        return true;
    };
    while (!quit_.load()) {
        urgent.clear();
        fresh.clear();
        rest.clear();
        opening.clear();
        reseeking.clear();
        prewarming.clear();
        cached_pending_.store(false);
        open_pending_.store(false);
        size_t done = open_cached();
        run_scan_hook(false);
        {
            std::lock_guard<platform::Mutex> lock(streams_mutex_);
            take_unreferenced_locked(Stream::Owner::Streamer, dead);
            for (const auto& s : streams_) {
                // Released (the mixer is done with it) or no longer referenced: freed by take_unreferenced_locked.
                if (s.use_count() <= 1 || s->released.load()) continue;
                // Only touch streams owned by streamer_; streams owned by mem_worker_ stay there permanently.
                if (s->owner() != Stream::Owner::Streamer) continue;
                const Stream::PrewarmState ps = s->prewarm_state();
                if (s->needs_reseek()) {
                    if (!s->cancelled.load() && !s->virtual_paused.load(std::memory_order_relaxed)) {
                        if (s->prefill_skipped()) opening.push_back(s);
                        else reseeking.push_back(s);
                    }
                } else if (!s->settled()) {
                    if (s->cancelled.load()) continue;
                    if (ps == Stream::PrewarmState::Live) opening.push_back(s);  // a voice still waits for it
                    else if (ps == Stream::PrewarmState::Queued) prewarming.push_back(s);
                } else if (ps == Stream::PrewarmState::Live && s->streamer_filled() &&
                           !s->virtual_paused.load(std::memory_order_relaxed) && !s->prefill_skipped() &&
                           s->wants_fill()) {
                    (!s->topped_up ? fresh : s->low() ? urgent : rest).emplace_back(s->available(), s);
                }
            }
        }
        if (!urgent.empty()) streams_low_.store(true, std::memory_order_release);
        dead.clear();  // frees their decoders and rings here, outside the lock
        // First top up truly needy playing streams: older ones below half (urgent) and newly opened ones
        // needing their first refill (fresh), emptiest first.
        bool low = false;
        bool critical = false;
        for (auto* list : {&urgent, &fresh}) {
            std::sort(list->begin(), list->end(), by_held);
            for (const auto& w : *list) {
                if (cached_pending_.exchange(false)) done += open_cached();
                if (w.second->released.load() || w.second->virtual_paused.load(std::memory_order_relaxed)) continue;
                w.second->note_worker(Stream::Owner::Streamer);
                const size_t got = w.second->fill(worker_fill_limit(*w.second));
                done += got;
                w.second->topped_up = true;
                low = low || w.second->low();
                critical = critical || w.second->critical();
                if (got > 0) platform::yield_thread();
            }
        }
        if (cached_pending_.exchange(false)) done += open_cached();
        // Prioritize opening newly requested live streams (and first-audible prefill-skipped wakeups)
        // ahead of already-healthy `rest` rings (>= 0.5 s buffered) so BGM/ambience top-ups never starve
        // cutscene or SFX opens. Only defer an open while an active playing stream is critically low
        // (< 0.25 s), and for at most 2 passes.
        opening.erase(std::remove_if(opening.begin(), opening.end(),
                                     [](const auto& s) {
                                         return (!s->needs_reseek() && s->settled()) || s->cancelled.load() ||
                                                s->released.load();
                                     }),
                      opening.end());
        streams_low_.store(low, std::memory_order_release);
        streams_critical_.store(critical, std::memory_order_release);
        if (critical && done > 0 && !opening.empty() && opens_held < 2) {
            opens_held++;
            continue;  // top up critically low playing streams before opening a new file
        }
        // Both types of promotion can run in this pass. Share the extra fill budget and
        // never spend it while an established stream still needs an urgent refill.
        int bonus_chunks = critical ? 0 : 3;
        bool more_ready_opens = false;
        if (!opening.empty()) {
            opens_held = 0;
            bool opened_one = false;
            for (const auto& s : opening) {
                if (s->cancelled.load() || s->released.load()) continue;
                if (s->needs_reseek()) {
                    if (s->virtual_paused.load(std::memory_order_relaxed)) continue;
                    if (opened_one) {
                        more_ready_opens = true;
                        break;
                    }
                    if (reseek(*s, bonus_chunks)) {
                        done++;
                        opened_one = true;
                    }
                    continue;
                }
                if (s->settled()) continue;
                const std::shared_ptr<const ClipAudio>& clip = s->clip();
                const ClipAudio::State state = clip->state();
                if (state == ClipAudio::State::Pending && loader_running_) {
                    load_clip(clip, LoadPriority::Urgent, s.get());  // the loader reads it; the stream opens on a later pass
                    continue;
                }
                if (opened_one) {
                    more_ready_opens = true;
                    break;
                }
                if (state == ClipAudio::State::Failed || (state == ClipAudio::State::Pending && !clip->read())) {
                    s->fail();
                } else {
                    s->note_worker(Stream::Owner::Streamer);
                    open_on_worker(*s, false, OpenTimes::Opener::Streamer);
                }
                done++;
                opened_one = true;
                platform::yield_thread();
            }
        }
        if (more_ready_opens) open_pending_.store(true, std::memory_order_release);
        if (!more_ready_opens && !reseeking.empty()) {
            for (const auto& s : reseeking) {
                if (s->cancelled.load() || s->released.load() ||
                    s->virtual_paused.load(std::memory_order_relaxed) || !s->needs_reseek())
                    continue;
                if (reseek(*s, bonus_chunks)) done++;
                break;
            }
        }
        // Now top up already-healthy playing streams (`rest`), skipping when more ready live opens are
        // still queued from a play burst and yielding immediately if a new live stream arrives.
        if (!more_ready_opens) {
            std::sort(rest.begin(), rest.end(), by_held);
            for (const auto& w : rest) {
                if (cached_pending_.exchange(false)) done += open_cached();
                if (open_pending_.exchange(false)) break;
                if (w.second->released.load() || w.second->virtual_paused.load(std::memory_order_relaxed)) continue;
                w.second->note_worker(Stream::Owner::Streamer);
                const size_t got = w.second->fill(worker_fill_limit(*w.second));
                done += got;
                w.second->topped_up = true;
                low = low || w.second->low();
                critical = critical || w.second->critical();
                if (got > 0) platform::yield_thread();
            }
        }
        streams_low_.store(low, std::memory_order_relaxed);
        streams_critical_.store(critical, std::memory_order_relaxed);
        // Background pre-warm opens (AudioClip.LoadAudioData on streaming clips): one per pass once no live
        // streams are waiting to open or low.
        if (opening.empty() && !low && !critical && !prewarming.empty() && !open_pending_.load(std::memory_order_relaxed)) {
            for (const auto& s : prewarming) {
                if (s->cancelled.load() || s->released.load() || s->settled()) continue;
                const std::shared_ptr<const ClipAudio>& clip = s->clip();
                const ClipAudio::State state = clip->state();
                if (state == ClipAudio::State::Pending && loader_running_) {
                    load_clip(clip, LoadPriority::Background, s.get());
                    continue;
                }
                if (state == ClipAudio::State::Failed || (state == ClipAudio::State::Pending && !clip->read())) {
                    s->fail();
                    s->set_prewarm_state(Stream::PrewarmState::Live);
                } else {
                    s->note_worker(Stream::Owner::Streamer);
                    open_prewarm_on_worker(*s, false, OpenTimes::Opener::Streamer);
                }
                done++;
                platform::yield_thread();
                break;
            }
        }
        const int idle_ms = config_.worker_idle_ms > 0 ? config_.worker_idle_ms : kWorkerIdleMs;
        if (done == 0 && !quit_.load()) {
            if (!streamer_wake_.wait_for(idle_ms * 1e-3) && !quit_.load())
                streamer_idle_timeouts_.fetch_add(1, std::memory_order_release);
        }
    }
}

void Mixer::loader_main() {
    WorkerThreadLogs worker_logs;
    // Between the pieces of a background load/upgrade/prime, wait while a stream that plays is below
    // half its ring (up to 100 ms a piece) so streamer refills go first to the card.
    const ClipAudio::Yield give_way = [this] {
        for (int i = 0; i < 50 && streams_low_.load(std::memory_order_relaxed) && !quit_.load(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    };
    // Urgent Play loads (a live voice waiting silent for its first sample) only yield briefly (up to
    // 20 ms a piece) and only when a playing stream is critically low (< 0.25 s), so normal fresh-stream
    // top-ups never add 100+ ms artificial stalls per chunk to first-play start latency.
    const ClipAudio::Yield give_way_urgent = [this] {
        for (int i = 0; i < 10 && streams_critical_.load(std::memory_order_relaxed) && !quit_.load(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    };
    const auto by_length = [](const Prime& a, const Prime& b) {
        return a.length != b.length ? a.length > b.length : a.order > b.order;
    };
    // A play's read, full-cache upgrade, Vorbis setup pre-warm, or creation-time preload (or the end) is waiting:
    // it goes before any streaming prime, and wakes the loader.
    const auto urgent = [this] {
        return quit_.load() || !load_queue_.empty() || !upgrade_queue_.empty() || !decode_queue_.empty() ||
               !vorbis_prewarm_queue_.empty() || !preload_queue_.empty();
    };
    // What a prime gives way to: a stream that plays below half, a read the frame waits for in progress or ended in
    // the last kPrimeQuietMs.
    const auto busy = [this] {
        return streams_low_.load(std::memory_order_relaxed) || io::foreground_recent(kPrimeQuietMs * 1e-3);
    };
    // What background CPU-heavy decode_once / Vorbis prewarm jobs give way to on Core 2: live stream
    // refills below half ring or pending live voice opens on either worker.
    const auto workers_busy = [this] {
        return streams_critical_.load(std::memory_order_acquire) ||
               streams_low_.load(std::memory_order_acquire) ||
               mem_low_.load(std::memory_order_acquire) ||
               mem_open_pending_.load(std::memory_order_acquire) ||
               open_pending_.load(std::memory_order_acquire);
    };
    // A clip's decode-once (ClipAudio::begin_decode), done a piece at a time: between pieces a play's read or a
    // full-cache upgrade goes first, so a 3 s clip's decode (about 0.14 s on the PS Vita) never holds one up.
    // DecodeJob owns its own shared_ptr<const ClipAudio>; job_clip is also declared first so job destroys first.
    std::shared_ptr<const ClipAudio> job_clip;
    ClipAudio::DecodeJobPtr job;
    while (true) {
        std::shared_ptr<const ClipAudio> clip;
        VorbisPrewarmKey vorbis_key;
        bool vorbis_prewarm = false;
        bool prime = false;
        bool urgent_play = false;
        bool upgrade = false;
        bool decode = false;
        bool step = false;
        {
            std::unique_lock<platform::Mutex> lock(load_mutex_);
            // Waits on load_wake_ outside the lock; whatever a queue got meanwhile was notified and wakes it.
            const auto wait_for_wake = [&](double seconds) {
                lock.unlock();
                if (seconds < 0) load_wake_.wait();
                else load_wake_.wait_for(seconds);
                lock.lock();
            };
            // Until something urgent is queued or `seconds` passed: true if it was.
            const auto wait_urgent = [&](double seconds) {
                const double end = now_seconds() + seconds;
                while (!urgent()) {
                    const double left = end - now_seconds();
                    if (left <= 0) return false;
                    wait_for_wake(left);
                }
                return true;
            };
            while (!quit_.load() && !job && load_queue_.empty() && upgrade_queue_.empty() && decode_queue_.empty() &&
                   vorbis_prewarm_queue_.empty() && preload_queue_.empty() && prime_queue_.empty())
                wait_for_wake(-1);
            if (quit_.load()) return;
            if (!load_queue_.empty()) {
                clip = std::move(load_queue_.front());
                load_queue_.erase(load_queue_.begin());
                if (clip->state() != ClipAudio::State::Pending) continue;
                urgent_play = true;
            } else if (!upgrade_queue_.empty()) {
                clip = std::move(upgrade_queue_.front());
                upgrade_queue_.erase(upgrade_queue_.begin());
                upgrade = true;
            } else if (job || !decode_queue_.empty()) {
                // Back off briefly whenever live stream refills or live voice opens need Core 2,
                // sleeping on load_wake_ so urgent load_queue_ / upgrade_queue_ / quit wake immediately.
                if (workers_busy()) {
                    wait_for_wake(3e-3);
                    continue;
                }
                if (job) {
                    step = true;
                } else {
                    clip = decode_queue_.front().lock();
                    decode_queue_.erase(decode_queue_.begin());
                    if (!clip) continue;  // freed since its play
                    decode = true;
                }
            } else if (!vorbis_prewarm_queue_.empty()) {
                if (workers_busy()) {
                    wait_for_wake(3e-3);
                    continue;
                }
                vorbis_key = vorbis_prewarm_queue_.front();
                vorbis_prewarm_queue_.erase(vorbis_prewarm_queue_.begin());
                vorbis_prewarm = true;
            } else if (!preload_queue_.empty()) {
                clip = preload_queue_.front().lock();
                preload_queue_.erase(preload_queue_.begin());
                if (!clip || clip->state() != ClipAudio::State::Pending) continue;
            } else {
                // A prime, once nothing more urgent waits: the gap since the last read, then for as long as the loader
                // has something to give way to. Its waits are on load_wake_, so a play queued meanwhile wakes it and is
                // read first; and a prime never starts while there is something to give way to, however long.
                const double t0 = now_seconds();
                bool woken = wait_urgent(kPrimeGapMs * 1e-3);
                while (!woken && busy()) woken = wait_urgent(2e-3);
                prime_stats_.gave_way_seconds += now_seconds() - t0;
                if (quit_.load()) return;
                if (woken || prime_queue_.empty()) continue;
                std::pop_heap(prime_queue_.begin(), prime_queue_.end(), by_length);
                clip = std::move(prime_queue_.back().clip);
                prime_queue_.pop_back();
                if (clip->state() != ClipAudio::State::Pending) {  // read for a play meanwhile
                    prime_stats_.played_first++;
                    continue;
                }
                prime = true;
            }
        }
        if (vorbis_prewarm) {
            (void)audio::prewarm_vorbis_setup(vorbis_key.channels, vorbis_key.rate, vorbis_key.crc);
            platform::yield_thread();
            continue;
        }
        if (upgrade) {
            give_way();
            if (clip->upgrade_read_ahead(give_way) && clip->plays_since_evict() >= 2 && clip->wants_decode())
                queue_decode(clip);
            platform::yield_thread();
            continue;
        }
        if (decode) {
            job = clip->begin_decode();  // from memory: no read of the card to give way to
            if (job) job_clip = std::move(clip);
            // Loop back so urgent loads and workers_busy() are checked before the first step_decode() chunk.
            continue;
        }
        if (step) {
            const bool done = ClipAudio::step_decode(*job, kDecodePieceFrames);
            if (has_loader_decode_step_hook_.load(std::memory_order_relaxed)) {
                std::function<void(bool)> hook;
                {
                    std::lock_guard<platform::Mutex> lock(test_hook_mutex_);
                    hook = loader_decode_step_hook_;
                }
                if (hook) hook(done);
            }
            if (done) {
                job.reset();
                job_clip.reset();
            }
            // Cooperatively yield between decode_once pieces so equal-priority audio workers
            // (radical_audio_mem / radical_audio_stream) on Vita's FIFO scheduler never wait
            // behind a multi-chunk decode_once job while holding __malloc_lock or opening streams.
            // Do not sleep in give_way() here: immediately loop back to re-inspect urgent
            // load_queue_ / upgrade_queue_ items before any low-stream backoff.
            platform::yield_thread();
            continue;
        }
        const ClipAudio::Yield& read_yield = urgent_play ? give_way_urgent : give_way;
        if (!prime) read_yield();
        ClipAudio::ReadTimes t;
        const bool ok = clip->read(&t, read_yield, prime ? prefill() : 0);
        if (prime) {
            std::lock_guard<platform::Mutex> lock(load_mutex_);
            if (t.no_room) {
                prime_stats_.no_room++;
                prime_stats_.no_room_reads += t.read;
            } else if (t.read) {
                prime_stats_.primed++;
            }
            prime_stats_.seconds += t.seconds;
            if (t.read && !t.no_room) primes_.fetch_add(1);
        }
        if (t.read) {
            if (!prime) {  // a prime's time is its own (prime_stats), not a play's
                worker_reads_.fetch_add(1);
                worker_ns_.fetch_add(int64_t(t.seconds * 1e9));
            }
            if (open_hook_) {
                OpenTimes o;
                o.clip = clip.get();
                o.worker = true;
                o.clip_read = true;
                o.prime = prime;
                o.ok = ok || t.no_room;
                o.decoder_seconds = t.seconds;
                o.file_seconds = t.file_seconds;
                open_hook_(o);
            }
        }
        bool wake_mem = false;
        bool wake_streamer = false;
        {
            std::lock_guard<platform::Mutex> lock(streams_mutex_);
            for (const auto& s : streams_) {
                if (s.use_count() <= 1 || s->released.load() || s->settled() || s->cancelled.load() ||
                    s->clip() != clip)
                    continue;
                if (s->owner() == Stream::Owner::MemWorker) {
                    if (s->prewarm_state() == Stream::PrewarmState::Live)
                        mem_open_pending_.store(true, std::memory_order_release);
                    wake_mem = true;
                } else {
                    if (s->prewarm_state() == Stream::PrewarmState::Live) {
                        if (ok && clip->start_cached(s->requested_frame(), prefill()))
                            cached_pending_.store(true, std::memory_order_release);
                        open_pending_.store(true, std::memory_order_release);
                    }
                    wake_streamer = true;
                }
            }
        }
        if (wake_mem) mem_wake_.notify();
        if (wake_streamer) streamer_wake_.notify();  // its streams can open now
        // Re-check wants_decode() after Pending -> Ready: a PlayOnAwake burst while Pending skipped
        // open_stream()'s wants_decode() check, so plays_since_evict() >= 2 is already recorded now.
        if (ok && clip->plays_since_evict() >= 2 && clip->wants_decode()) queue_decode(clip);
        platform::yield_thread();
    }
}

}  // namespace radical::audio
