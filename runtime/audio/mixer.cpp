#include "audio/mixer.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>

#include "core/log.h"

namespace radical::audio {

// --- Stream ---------------------------------------------------------------------------------------

Stream::Stream(std::shared_ptr<const ClipAudio> clip, std::unique_ptr<Decoder> decoder, size_t capacity_frames,
               bool loop_)
    : clip_(std::move(clip)), decoder_(std::move(decoder)), channels_(clip_->channels()), capacity_(capacity_frames) {
    ring_.resize(capacity_ * size_t(channels_));
    loop.store(loop_);
    position_ = decoder_->position();
    first_frame_ = position_;
    state_.store(kOpened, std::memory_order_release);
}

Stream::Stream(std::shared_ptr<const ClipAudio> clip, int64_t frame, bool loop_)
    : clip_(std::move(clip)), channels_(clip_->channels()), first_frame_(frame) {
    loop.store(loop_);
}

bool Stream::open(size_t capacity_frames, size_t prefill, OpenTimes* times) {
    const double t0 = now_seconds();
    decoder_ = clip_->open(first_frame_);
    if (!decoder_) {
        fail();
        if (times) times->ok = false;
        return false;
    }
    channels_ = clip_->channels();
    capacity_ = capacity_frames;
    ring_.resize(capacity_ * size_t(channels_));
    position_ = decoder_->position();
    first_frame_ = position_;
    const double t1 = now_seconds();
    const size_t first = fill(int64_t(std::min(capacity_, prefill)));
    if (times) {
        times->frame = first_frame_;
        times->decoder_seconds = t1 - t0;
        times->fill_seconds = now_seconds() - t1;
        times->file_seconds = decoder_->file_seconds();
        times->frames = first;
    }
    state_.store(kOpened, std::memory_order_release);
    return true;
}

void Stream::fail() {
    error_.store(true);
    finished_.store(true, std::memory_order_release);
    state_.store(kFailed, std::memory_order_release);
}

bool Stream::wants_fill() const {
    if (!opened()) return false;
    if (finished_.load(std::memory_order_relaxed) && (error_.load() || !loop.load())) return false;
    return capacity_ - available() >= capacity_ / 4;
}

size_t Stream::fill(int64_t max_frames) {
    if (error_.load()) return 0;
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
            if (!decoder_->seek(0)) {
                error_.store(true);
                finished_.store(true, std::memory_order_release);
                break;
            }
            position_ = 0;
            finished_.store(false, std::memory_order_release);
        }
        const size_t at = w % capacity_;
        const int64_t n = std::min<int64_t>({int64_t(room), int64_t(capacity_ - at), length - position_});
        float* dst = &ring_[at * size_t(channels_)];
        int64_t got = decoder_->read(dst, n);
        if (got <= 0) {
            if (decoder_->failed()) {
                RERROR("audio", "clip '%s': decode error at frame %lld", clip_->name().c_str(), (long long)position_);
                error_.store(true);
                finished_.store(true, std::memory_order_release);
                break;
            }
            // The data ends before the header's sample count: pad with silence to the length,
            // so positions stay exact.
            if (!warned_short_) {
                warned_short_ = true;
                RWARN("audio", "clip '%s': data ends at frame %lld of %lld; padding with silence", clip_->name().c_str(),
                      (long long)position_, (long long)length);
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
    size_t r = read_.load(std::memory_order_relaxed);
    const size_t n = std::min(frames, write_.load(std::memory_order_acquire) - r);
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
    const size_t r = read_.load(std::memory_order_relaxed);
    const size_t n = std::min(frames, write_.load(std::memory_order_acquire) - r);
    read_.store(r + n, std::memory_order_release);
    return n;
}

bool Stream::drained() const {
    if (state_.load(std::memory_order_acquire) == kFailed) return true;
    return finished_.load(std::memory_order_acquire) && (error_.load() || !loop.load()) && available() == 0;
}

Source::Source() : shared(std::make_shared<SourceShared>()) {}

// --- Voices and commands --------------------------------------------------------------------------

namespace {
constexpr int kChunk = 256;  // frames a voice takes from its stream at a time
constexpr int kRampFrames = 64;  // volume changes ramp over this many frames
}  // namespace

struct Mixer::Voice {
    std::shared_ptr<SourceShared> src;
    uint32_t serial = 0;
    bool oneshot = false;
    std::shared_ptr<Stream> stream;
    int64_t length = 0;
    int channels = 2;
    int clip_rate = 44100;
    double start_at = -1;  // output frame where first_frame plays (fractional); <0: as soon as possible
    int64_t end_at = INT64_MAX;
    bool started = false, paused = false, ignore_listener_pause = false, done = false;
    float volume = 1, scale = 1, pitch = 1, pan = 0;
    bool mute = false;
    int priority = 128;
    // Output gains, ramped toward the target.
    float gl = 0, gr = 0;
    bool gains_set = false;
    // Resampler: cur/next are clip frames cur_index and the one after it, frac between them.
    uint32_t frac = 0;
    float cur[2] = {0, 0}, next[2] = {0, 0};
    int64_t cur_index = 0;
    int64_t first_frame = 0;  // where the stream starts
    double due = 0;           // the output frame it was asked to start at: the clock at its Play, or its schedule
    bool primed = false, next_wrapped = false;
    // A wrapped first frame set aside when the loop was turned off at the boundary, in case it
    // is turned on again before the end.
    float held[2] = {0, 0};
    bool held_valid = false;
    // Frames the cursor moved past while the stream had none (an underrun): the voice keeps time
    // with the DSP clock, plays silence for them, and drops them when they arrive.
    int64_t missing = 0;
    float chunk[kChunk * kMaxChannels];
    int chunk_pos = 0, chunk_len = 0;

    bool advance(bool loop_now);  // to the next clip frame; false at the end without a loop
    bool pull(float out[2]) {
        if (chunk_pos == chunk_len) {
            if (missing > 0) missing -= int64_t(stream->skip(size_t(missing)));
            chunk_len = missing > 0 ? 0 : int(stream->read(chunk, kChunk));
            chunk_pos = 0;
            if (chunk_len == 0) {
                out[0] = out[1] = 0;
                missing++;
                return false;
            }
        }
        const float* f = &chunk[chunk_pos++ * channels];
        out[0] = f[0];
        out[1] = channels >= 2 ? f[1] : f[0];
        return true;
    }
    size_t buffered() const {
        const int64_t have = int64_t(chunk_len - chunk_pos) + int64_t(stream->available()) - missing;
        return size_t(std::max<int64_t>(0, have));
    }
    // Unity's virtualisation order within a priority: the loudest first. Muted counts as silent.
    float audibility() const {
        if (mute) return 0.0f;
        const float p = std::clamp(pan, -1.0f, 1.0f);
        return volume * scale * std::max(p > 0 ? 1.0f - p : 1.0f, p < 0 ? 1.0f + p : 1.0f);
    }
    void reset_stream(std::shared_ptr<Stream> s, int64_t frame) {
        stream = std::move(s);
        chunk_pos = chunk_len = 0;
        missing = 0;
        held_valid = false;
        primed = false;
        frac = 0;
        first_frame = frame;
        cur_index = frame;
    }
};

struct Mixer::Command {
    enum Type { Play, OneShot, Stop, Params, Pause, SetStream, ScheduleStart, ScheduleEnd, Listener } type;
    explicit Command(Type t) : type(t) {}
    std::shared_ptr<SourceShared> src;
    uint32_t serial = 0;
    Voice* voice = nullptr;  // Play, OneShot: built on the main thread
    std::shared_ptr<Stream> stream;
    int64_t frame = 0;  // SetStream: clip frame
    double at = -1;     // DSP frame (fractional for scheduled starts)
    float volume = 1, pitch = 1, pan = 0;
    bool mute = false, stop_one_shots = true, ignore_listener_pause = false, paused = false;
    int priority = 128;
};

// --- Mixer ----------------------------------------------------------------------------------------

Mixer::Mixer(const MixerConfig& config) : config_(config) {
    if (config_.block <= 0) config_.block = 1024;
    pending_ = new std::vector<Command>();
    taken_ = new std::vector<Command>();
    pending_->reserve(256);
    taken_->reserve(256);
    voices_.reserve(1024);
    dead_.reserve(1024);
    block_buf_.assign(size_t(config_.block) * 2, 0.0f);
    block_used_ = config_.block;
    if (!config_.frame_driven && !streamer_.start("radical_audio_stream", [this] { streamer_main(); })) {
        // No thread for the streamer: render() fills the streams itself, as in a frame-driven run.
        RWARN("audio", "no streamer thread: streams are decoded by the mixer as it renders");
        config_.frame_driven = true;
    }
    if (!config_.frame_driven) {
        loader_running_ = loader_.start("radical_audio_load", [this] { loader_main(); });
        if (!loader_running_) RWARN("audio", "no loader thread: the streamer reads clips itself");
    }
}

Mixer::~Mixer() {
    quit_.store(true);
    {
        std::lock_guard<std::mutex> lock(load_mutex_);  // so the loader can't miss the wake-up
    }
    load_cv_.notify_all();
    streamer_cv_.notify_all();
    loader_.join();
    streamer_.join();
    for (Voice* v : voices_) delete v;
    for (Voice* v : dead_) delete v;
    for (Voice* v : graveyard_) delete v;
    for (Command& c : *pending_) delete c.voice;
    delete pending_;
    delete taken_;
}

void Mixer::push(Command&& c) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    pending_->push_back(std::move(c));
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

void Mixer::load_clip(const std::shared_ptr<const ClipAudio>& clip) {
    if (!clip || clip->state() != ClipAudio::State::Pending) return;
    if (config_.frame_driven) {
        clip->read();
        return;
    }
    if (!clip->claim_load()) return;  // queued already
    {
        std::lock_guard<std::mutex> lock(load_mutex_);
        load_queue_.push_back(clip);
    }
    load_cv_.notify_one();
}

size_t Mixer::capacity_for(const ClipAudio& clip) const {
    // A file stream holds half a second; a clip in memory only what the next blocks need.
    return clip.in_memory() ? size_t(std::max(4096, config_.block * 4))
                            : size_t(std::max(clip.rate() / 2, config_.block * 8));
}

void Mixer::collect() {
    std::vector<Voice*> dead;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        dead.swap(graveyard_);
    }
    for (Voice* v : dead) delete v;
    std::lock_guard<std::mutex> lock(streams_mutex_);
    streams_.erase(std::remove_if(streams_.begin(), streams_.end(),
                                  [](const std::shared_ptr<Stream>& s) { return s.use_count() == 1; }),
                   streams_.end());
}

std::shared_ptr<Stream> Mixer::open_stream(const std::shared_ptr<const ClipAudio>& clip, int64_t frame, bool loop) {
    // A voice reads at most kMaxChannels per frame (Voice::chunk); FSB5 parsing and from_pcm16
    // already refuse more, this guards any other way a clip is made.
    if (clip->state() == ClipAudio::State::Failed) return nullptr;  // logged when its read failed
    if (clip->channels() < 1 || clip->channels() > kMaxChannels) {
        RWARN("audio", "clip '%s' has %d channels; not played", clip->name().c_str(), clip->channels());
        return nullptr;
    }
    if (!config_.frame_driven) {
        // The streamer opens it (and has the clip read first if it isn't): nothing here touches the file.
        auto s = std::make_shared<Stream>(clip, frame, loop);
        {
            std::lock_guard<std::mutex> lock(streams_mutex_);
            streams_.push_back(s);
        }
        streamer_cv_.notify_one();
        return s;
    }
    if (!clip->read()) return nullptr;
    const double t0 = now_seconds();
    std::unique_ptr<Decoder> d = clip->open(frame);
    if (!d) return nullptr;
    const size_t capacity = capacity_for(*clip);
    auto s = std::make_shared<Stream>(clip, std::move(d), capacity, loop);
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
        std::lock_guard<std::mutex> lock(streams_mutex_);
        streams_.push_back(s);
    }
    return s;
}

void Mixer::play(Source& s, When when, double value) {
    collect();
    if (!s.clip) {
        RWARN("audio", "AudioSource.Play: no clip");
        return;
    }
    const int64_t length = s.clip->length();
    const int64_t start = std::clamp<int64_t>(s.start_frame, 0, std::max<int64_t>(0, length - 1));
    std::shared_ptr<Stream> stream = open_stream(s.clip, start, s.loop);
    s.serial++;
    s.paused = false;
    s.start_frame = 0;
    s.stream = stream;
    s.active = stream != nullptr;
    s.scheduled_start = -1;
    if (!stream) {
        // Nothing will play; tell the mixer to drop the old voice.
        Command c(Command::Stop);
        c.src = s.shared;
        c.stop_one_shots = false;
        push(std::move(c));
        return;
    }
    double at = -1;
    if (when == When::AtDsp && value > 0) at = value * double(config_.rate);
    else if (when == When::AfterSeconds && value > 0) at = double(dsp_frames()) + value * double(config_.rate);
    if (at > double(dsp_frames())) s.scheduled_start = at;

    auto* v = new Voice();
    v->due = std::max(at, double(dsp_frames()));
    v->src = s.shared;
    v->serial = s.serial;
    v->length = length;
    v->channels = s.clip->channels();
    v->clip_rate = s.clip->rate();
    v->start_at = at;
    v->volume = s.volume;
    v->pitch = s.pitch;
    v->pan = s.pan;
    v->mute = s.mute;
    v->priority = s.priority;
    v->ignore_listener_pause = s.ignore_listener_pause;
    v->reset_stream(stream, start);
    Command c(Command::Play);
    c.src = s.shared;
    c.serial = s.serial;
    c.voice = v;
    push(std::move(c));
}

void Mixer::play_one_shot(Source& s, const std::shared_ptr<const ClipAudio>& clip, float volume_scale) {
    collect();
    if (!clip) return;
    std::shared_ptr<Stream> stream = open_stream(clip, 0, false);
    if (!stream) return;
    s.oneshot_serial++;
    auto* v = new Voice();
    v->src = s.shared;
    v->serial = s.oneshot_serial;
    v->oneshot = true;
    v->length = clip->length();
    v->channels = clip->channels();
    v->clip_rate = clip->rate();
    v->volume = s.volume;
    v->scale = volume_scale;
    v->pitch = s.pitch;
    v->pan = s.pan;
    v->mute = s.mute;
    v->priority = s.priority;
    v->ignore_listener_pause = s.ignore_listener_pause;
    v->paused = s.paused;
    v->due = double(dsp_frames());
    v->reset_stream(stream, 0);
    Command c(Command::OneShot);
    c.src = s.shared;
    c.serial = s.oneshot_serial;
    c.voice = v;
    push(std::move(c));
}

void Mixer::stop(Source& s, bool stop_one_shots) {
    s.serial++;
    s.active = false;
    s.paused = false;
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
    // A new clip stops what the source plays (its one-shots go on).
    if (main_alive(s)) stop(s, false);
    s.clip = std::move(clip);
    s.start_frame = 0;
}

void Mixer::set_loop(Source& s, bool loop) {
    s.loop = loop;
    if (s.stream) s.stream->loop.store(loop);
}

void Mixer::update_params(Source& s) {
    Command c(Command::Params);
    c.src = s.shared;
    c.volume = s.volume;
    c.pitch = s.pitch;
    c.pan = s.pan;
    c.mute = s.mute;
    c.priority = s.priority;
    c.ignore_listener_pause = s.ignore_listener_pause;
    push(std::move(c));
}

bool Mixer::main_alive(const Source& s) const { return s.active && s.shared->ended_serial.load() != s.serial; }

void Mixer::set_position(Source& s, int64_t frame) {
    const int64_t length = s.clip ? s.clip->length() : 0;
    frame = std::clamp<int64_t>(frame, 0, std::max<int64_t>(0, length - 1));
    if (!main_alive(s) || !s.clip) {
        s.active = false;
        s.start_frame = frame;
        return;
    }
    std::shared_ptr<Stream> stream = open_stream(s.clip, frame, s.loop);
    if (!stream) return;
    s.stream = stream;
    Command c(Command::SetStream);
    c.src = s.shared;
    c.serial = s.serial;
    c.stream = std::move(stream);
    c.frame = frame;
    push(std::move(c));
    collect();
}

int64_t Mixer::position(const Source& s) const {
    if (!main_alive(s)) return s.start_frame;
    if (s.shared->position_serial.load() == s.serial) return s.shared->position.load();
    return 0;
}

void Mixer::set_scheduled_start(Source& s, double dsp_time) {
    if (!main_alive(s) || s.scheduled_start < 0) return;  // Unity: only for a PlayScheduled sound not yet started
    Command c(Command::ScheduleStart);
    c.src = s.shared;
    c.serial = s.serial;
    c.at = dsp_time * double(config_.rate);
    s.scheduled_start = c.at;
    push(std::move(c));
}

void Mixer::set_scheduled_end(Source& s, double dsp_time) {
    if (!main_alive(s)) return;
    Command c(Command::ScheduleEnd);
    c.src = s.shared;
    c.serial = s.serial;
    c.at = dsp_time * double(config_.rate);
    push(std::move(c));
}

bool Mixer::is_playing(const Source& s) const {
    if (s.paused) return false;
    const SourceShared& sh = *s.shared;
    if (main_alive(s)) return true;
    // One-shots: queued and not yet seen by the mixer, or live there with no stop queued.
    const uint32_t seen = sh.oneshot_seen.load();
    if (int32_t(s.oneshot_serial - std::max(seen, s.oneshot_mark)) > 0 && s.oneshot_serial != s.oneshot_mark)
        return true;
    return sh.stop_seen.load() == s.stop_serial && sh.oneshots_live.load() > 0;
}

void Mixer::set_listener_volume(float v) {
    listener_volume_ = std::max(0.0f, v);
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

// --- Mixer thread ---------------------------------------------------------------------------------

void Mixer::apply(Command& c) {
    auto end_voice = [&](Voice* v) {
        if (v->done) return;
        v->done = true;
        if (v->oneshot) v->src->oneshots_live.fetch_sub(1);
    };
    switch (c.type) {
        case Command::Play:
            if (c.voice->start_at < double(clock_.load(std::memory_order_relaxed))) c.voice->start_at = -1;  // late: now
            for (Voice* v : voices_)
                if (v->src == c.src && !v->oneshot) end_voice(v);
            voices_.push_back(c.voice);
            c.voice = nullptr;
            break;
        case Command::OneShot:
            c.voice->src->oneshots_live.fetch_add(1);
            voices_.push_back(c.voice);
            c.voice = nullptr;
            c.src->oneshot_seen.store(c.serial);
            break;
        case Command::Stop:
            for (Voice* v : voices_)
                if (v->src == c.src && (!v->oneshot || c.stop_one_shots)) end_voice(v);
            if (c.stop_one_shots) c.src->stop_seen.store(c.serial);
            break;
        case Command::Params:
            for (Voice* v : voices_)
                if (v->src == c.src) {
                    v->volume = c.volume;
                    v->pitch = c.pitch;
                    v->pan = c.pan;
                    v->mute = c.mute;
                    v->priority = c.priority;
                    v->ignore_listener_pause = c.ignore_listener_pause;
                }
            break;
        case Command::Pause:
            for (Voice* v : voices_)
                if (v->src == c.src) v->paused = c.paused;
            break;
        case Command::SetStream:
            for (Voice* v : voices_)
                if (v->src == c.src && !v->oneshot && v->serial == c.serial && !v->done) v->reset_stream(c.stream, c.frame);
            break;
        case Command::ScheduleStart:
            for (Voice* v : voices_)
                if (v->src == c.src && !v->oneshot && v->serial == c.serial && !v->started) v->start_at = c.at;
            break;
        case Command::ScheduleEnd:
            for (Voice* v : voices_)
                if (v->src == c.src && !v->oneshot && v->serial == c.serial) v->end_at = int64_t(std::llround(c.at));
            break;
        case Command::Listener:
            master_target_ = c.volume;
            paused_all_ = c.paused;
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
    const int n = config_.block;
    const int64_t now = clock_.load(std::memory_order_relaxed);
    {
        std::unique_lock<std::mutex> lock(queue_mutex_, std::defer_lock);
        if (config_.frame_driven) lock.lock();
        else (void)lock.try_lock();  // never wait on the main thread; take the queue next block instead
        if (lock.owns_lock()) {
            std::swap(pending_, taken_);
            if (!dead_.empty()) {
                graveyard_.insert(graveyard_.end(), dead_.begin(), dead_.end());
                dead_.clear();
            }
            lock.unlock();
            for (Command& c : *taken_) apply(c);
            taken_->clear();
        }
    }
    std::memset(out, 0, size_t(n) * 2 * sizeof(float));

    // Voice limits: the voices that would sound this block, by priority (0 first) and then
    // audibility (Unity: "the loudest voice is picked"; muted is silent); past the real voices
    // they run silently (virtual), past the virtual ones they stop.
    //
    // AudioListener.pause (Unity's documented behaviour): sources pause except those with
    // ignoreListenerPause, dspTime is frozen, new plays start paused and scheduled starts and ends
    // are frozen in time, since they are on the DSP clock.
    order_.clear();
    int waiting = 0;
    for (Voice* v : voices_) {
        if (v->done || v->paused || (paused_all_ && !v->ignore_listener_pause)) continue;
        if (!v->started) {
            const Stream& st = *v->stream;
            if (!st.opened()) {
                // Its stream isn't open yet: the voice waits, silent and outside the limits. A clip
                // that can't be read or decoded ends it.
                if (st.drained()) finish_voice(*v);
                else waiting++;
                continue;
            }
            // The clip's own format now that it is read (a deferred clip had its declared one).
            v->channels = st.channels();
            v->clip_rate = st.clip()->rate();
            v->length = st.clip()->length();
            v->first_frame = v->cur_index = st.first_frame();
            if (first_output(*v, now) >= now + n) continue;
        }
        order_.push_back(v);
    }
    waiting_.store(waiting, std::memory_order_relaxed);
    if (int(order_.size()) > config_.real_voices) {
        std::stable_sort(order_.begin(), order_.end(), [](const Voice* a, const Voice* b) {
            if (a->priority != b->priority) return a->priority < b->priority;
            return a->audibility() > b->audibility();
        });
        for (size_t i = size_t(std::max(0, config_.virtual_voices)); i < order_.size(); i++) {
            finish_voice(*order_[i]);
            stats_.stolen++;
        }
        stats_.virtual_blocks++;
    }
    if (order_.size() > stats_.peak_voices) stats_.peak_voices = order_.size();
    for (size_t i = 0; i < order_.size(); i++) {
        Voice* v = order_[i];
        if (v->done) continue;
        mix_voice(*v, out, now, n, int(i) < config_.real_voices);
    }

    // Retire finished voices; the main thread frees them (collect()).
    for (size_t i = 0; i < voices_.size();) {
        Voice* v = voices_[i];
        if (!v->done) {
            if (!v->oneshot && v->started) {
                v->src->position.store(v->cur_index);
                v->src->position_serial.store(v->serial);
            }
            i++;
            continue;
        }
        stats_.voices_ended++;
        voices_[i] = voices_.back();
        voices_.pop_back();
        dead_.push_back(v);
    }
    if (config_.frame_driven) {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        graveyard_.insert(graveyard_.end(), dead_.begin(), dead_.end());
        dead_.clear();
    }

    // Listener volume, ramped.
    if (master_ != master_target_ || master_ != 1.0f) {
        const float from = master_, to = master_target_;
        for (int i = 0; i < n; i++) {
            const float g = i < kRampFrames ? from + (to - from) * float(i + 1) / float(kRampFrames) : to;
            out[2 * i] *= g;
            out[2 * i + 1] *= g;
        }
        master_ = to;
    }
    stats_.blocks++;
    if (!paused_all_) clock_.store(now + n, std::memory_order_release);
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
double Mixer::start_time(const Voice& v, int64_t now) const {
    if (v.start_at < double(now)) return double(now);
    // At a 1:1 rate the clip's frames sit on output frames: round, so they land exactly.
    if (v.pitch == 1.0f && v.clip_rate == config_.rate) return std::round(v.start_at);
    return v.start_at;
}

int64_t Mixer::first_output(const Voice& v, int64_t now) const {
    const double t = start_time(v, now);
    const double ratio = double(std::max(0.0f, v.pitch)) * double(v.clip_rate) / double(config_.rate);
    if (ratio <= 0) return std::max(now, int64_t(std::ceil(t)));
    return std::max(now, int64_t(std::floor(t - 1.0 / ratio)) + 1);
}

bool Mixer::Voice::advance(bool loop_now) {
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
                pull(cur);
            }
        }
        cur_index = 0;
    }
    next_wrapped = false;
    if (cur_index + 1 < length) {
        pull(next);
    } else if (loop_now) {
        next_wrapped = true;
        pull(next);
    } else {
        next[0] = next[1] = 0;
    }
    return true;
}

void Mixer::mix_voice(Voice& v, float* out, int64_t now, int n, bool audible) {
    const int64_t k0 = v.started ? now : first_output(v, now);
    if (k0 >= now + n) return;
    const int s = int(k0 - now);
    int e = n;
    bool ends_here = false;
    if (v.end_at < now + n) {
        e = std::max(s, int(v.end_at - now));
        ends_here = true;
    }
    Stream& st = *v.stream;
    const bool loop = st.loop.load();
    const double ratio = double(std::max(0.0f, v.pitch)) * double(v.clip_rate) / double(config_.rate);
    const uint64_t step = uint64_t(std::llround(ratio * 4294967296.0));
    // Where the resampler starts: before the first frame (a silent one) at a fraction.
    double start_pos = 0;
    if (!v.primed) {
        const double t = start_time(v, now);
        start_pos = std::max(0.0, (double(k0) - t) * ratio + 1.0);
    }
    // Input frames this block needs at most: what the resampler steps over, plus next.
    uint64_t need = v.primed ? ((uint64_t(v.frac) + step * uint64_t(e - s)) >> 32) + 2
                             : uint64_t(start_pos + ratio * double(e - s)) + 2;
    if (!loop) {
        const int64_t left = v.length - (v.primed ? v.cur_index + 2 : v.first_frame);
        need = std::min<uint64_t>(need, uint64_t(std::max<int64_t>(0, left)));
    }
    if (st.opened() && (!st.file_backed() || config_.frame_driven)) {
        if (v.buffered() < need) st.fill();
    }
    // A stream that is behind doesn't hold the voice: its cursor keeps time with the DSP clock
    // (silence for what is missing, dropped when it arrives), so scheduled joins still land.
    const int64_t missing_before = v.missing;
    if (!v.started) {
        v.started = true;
        stats_.voices_started++;
        const int64_t delay = std::max<int64_t>(0, int64_t(std::floor(double(k0) - v.due)));
        frame_starts_.fetch_add(1, std::memory_order_relaxed);
        for (int64_t m = frame_delay_max_.load(std::memory_order_relaxed);
             delay > m && !frame_delay_max_.compare_exchange_weak(m, delay, std::memory_order_relaxed);) {
        }
        if (delay > stats_.start_delay_max.load(std::memory_order_relaxed)) stats_.start_delay_max.store(delay);
    }

    const float vol = (v.mute || !audible) ? 0.0f : v.volume * v.scale;
    const float pan = std::clamp(v.pan, -1.0f, 1.0f);
    const float tl = vol * (pan > 0 ? 1.0f - pan : 1.0f);
    const float tr = vol * (pan < 0 ? 1.0f + pan : 1.0f);
    if (!v.gains_set) {
        v.gl = tl;
        v.gr = tr;
        v.gains_set = true;
    }
    const float gl0 = v.gl, gr0 = v.gr;
    const bool ramp = gl0 != tl || gr0 != tr;

    if (!v.primed) {
        v.primed = true;
        v.cur[0] = v.cur[1] = 0;
        v.cur_index = v.first_frame - 1;
        v.next_wrapped = false;
        if (!v.pull(v.next) && st.drained()) {
            finish_voice(v);
            return;
        }
        const double whole = std::floor(start_pos);
        v.frac = uint32_t(std::min(4294967295.0, (start_pos - whole) * 4294967296.0));
        for (int64_t k = int64_t(whole); k > 0; k--)
            if (!v.advance(loop)) {
                finish_voice(v);
                return;
            }
    }

    for (int i = s; i < e; i++) {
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
        const float f = float(v.frac) * (1.0f / 4294967296.0f);
        const float l = v.cur[0] + (v.next[0] - v.cur[0]) * f;
        const float r = v.cur[1] + (v.next[1] - v.cur[1]) * f;
        float gl = tl, gr = tr;
        if (ramp && i - s < kRampFrames) {
            const float t = float(i - s + 1) / float(kRampFrames);
            gl = gl0 + (tl - gl0) * t;
            gr = gr0 + (tr - gr0) * t;
        }
        out[2 * i] += l * gl;
        out[2 * i + 1] += r * gr;
        const uint64_t acc = uint64_t(v.frac) + step;
        v.frac = uint32_t(acc);
        for (uint64_t k = acc >> 32; k > 0; k--)
            if (!v.advance(loop_now)) {
                finish_voice(v);
                break;
            }
        if (v.done) break;
    }
    v.gl = tl;
    v.gr = tr;
    if (v.missing > missing_before) stats_.underruns++;
    if (ends_here) finish_voice(v);
}

void Mixer::open_on_streamer(Stream& s) {
    OpenTimes t;
    t.clip = s.clip().get();
    t.frame = s.first_frame();
    t.worker = true;
    const double t0 = now_seconds();
    s.open(capacity_for(*s.clip()), size_t(config_.block) * 4, &t);
    worker_opens_.fetch_add(1);
    worker_ns_.fetch_add(int64_t((now_seconds() - t0) * 1e9));
    if (open_hook_) open_hook_(t);
}

void Mixer::streamer_main() {
    std::vector<std::shared_ptr<Stream>> work, opening;
    while (!quit_.load()) {
        work.clear();
        opening.clear();
        {
            std::lock_guard<std::mutex> lock(streams_mutex_);
            for (const auto& s : streams_) {
                if (s.use_count() <= 1) continue;  // released; collect() frees it
                if (!s->settled()) opening.push_back(s);
                else if (s->file_backed() && s->wants_fill()) work.push_back(s);
            }
        }
        // New streams first: a voice waits for them, and the others hold a quarter of a second or more.
        size_t done = 0;
        for (const auto& s : opening) {
            const std::shared_ptr<const ClipAudio>& clip = s->clip();
            switch (clip->state()) {
                case ClipAudio::State::Pending:
                    if (loader_running_) {
                        load_clip(clip);  // the loader reads it; the stream opens on a later pass
                        continue;
                    }
                    if (!clip->read()) {
                        s->fail();
                        done++;
                        continue;
                    }
                    break;
                case ClipAudio::State::Failed:
                    s->fail();
                    done++;
                    continue;
                case ClipAudio::State::Ready:
                    break;
            }
            open_on_streamer(*s);
            done++;
        }
        opening.clear();
        for (const auto& s : work) done += s->fill(8192);
        work.clear();
        if (done == 0) {
            std::unique_lock<std::mutex> lock(streams_mutex_);
            streamer_cv_.wait_for(lock, std::chrono::milliseconds(4));
        }
    }
}

void Mixer::loader_main() {
    while (true) {
        std::shared_ptr<const ClipAudio> clip;
        {
            std::unique_lock<std::mutex> lock(load_mutex_);
            load_cv_.wait(lock, [this] { return quit_.load() || !load_queue_.empty(); });
            if (quit_.load()) return;
            clip = std::move(load_queue_.front());
            load_queue_.erase(load_queue_.begin());
        }
        ClipAudio::ReadTimes t;
        const bool ok = clip->read(&t);
        if (t.read) {
            worker_reads_.fetch_add(1);
            worker_ns_.fetch_add(int64_t(t.seconds * 1e9));
            if (open_hook_) {
                OpenTimes o;
                o.clip = clip.get();
                o.worker = true;
                o.clip_read = true;
                o.ok = ok;
                o.decoder_seconds = t.seconds;
                o.file_seconds = t.file_seconds;
                open_hook_(o);
            }
        }
        streamer_cv_.notify_one();  // its streams can open now
    }
}

}  // namespace radical::audio
