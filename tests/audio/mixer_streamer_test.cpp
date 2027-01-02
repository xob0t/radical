// Audio streamer, async loader, worker thread ownership, and mixer-thread allocation-free regression tests.
#include "mixer_test_common.h"

namespace {

using namespace radical::audio_test;

void check_underrun_records(bool start_silent) {
    // At 2:1 the four-block input prefill lasts two output blocks, including the last
    // output sample. The first underrun is just the resampler looking two frames ahead.
    BankSpec spec;
    spec.rate_index = 9;  // 48000
    spec.samples = 60000;
    auto gated = std::make_shared<GatedBytes>(make_bank(spec));
    const int dsp_start = start_silent ? 1024 : 0;  // one virtual block and one handoff block
    const int clip_start = 2 * dsp_start;
    gated->allowed = 0x3c + 8 + (clip_start + 2048) * 4;
    ClipAudio::set_read_ahead(4096, 8 << 20);
    std::string err;
    Source s;
    s.clip = ClipAudio::load("starved", gated, LoadType::Streaming, &err);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    MixerConfig cfg;
    cfg.rate = 24000;
    cfg.block = 512;
    cfg.trace_underruns = true;
    Mixer m(cfg);
    m.set_listener_volume(0.5f);
    m.set_bus(1, 0, 1, 0.5f);
    m.set_bus(2, 1, 0.5f, 1);
    s.bus_id = 2;
    s.bus_input_scale = 0.5f;
    s.volume = start_silent ? 0.0f : 0.5f;
    s.loop = true;
    m.play(s);
    float out[1024];
    if (start_silent) {
        check(wait_for([&] { return s.stream && s.stream->opened() && s.stream->prefill_skipped(); }),
              "underrun trace: silent start defers prefill");
        m.render(out, cfg.block);
        s.volume = 0.5f;
        m.update_params(s);
        m.render(out, cfg.block);
        m.collect();
    }
    const bool ready = wait_for([&] { return s.stream && s.stream->available() == 2048; });
    check(ready, "underrun trace: only the prefill is available");
    if (!ready) {
        gated->open_all = true;
        return;
    }
    m.render(out, cfg.block);
    m.render(out, cfg.block);
    const bool last_sample = out[1022] != 0;
    s.mute = true;
    m.update_params(s);
    m.render(out, cfg.block);  // ramp down
    m.render(out, cfg.block);  // muted path, before silent virtualization
    s.mute = false;
    m.update_params(s);
    bool no_heap;
    {
        TrackHeap heap;
        for (size_t i = 0; i < Mixer::kMaxUnderrunRecords; ++i) m.render(out, cfg.block);
        no_heap = !heap.allocs() && !heap.frees();
    }
    gated->open_all = true;
    const auto& rows = m.underrun_records();
    check(no_heap && rows.size() == Mixer::kMaxUnderrunRecords && m.stats().underruns == rows.size() + 3,
          "underrun trace: bounded without render heap activity, aggregate keeps counting");
    if (rows.size() < 4) return;
    const auto& first = rows.front();
    check(first.start == s.record && first.start && m.start_records()[first.start - 1].clip_name == "starved" &&
              first.owner == Stream::Owner::Streamer && !first.mixer_fills && !first.seek &&
              !first.available && first.capacity == s.stream->capacity() && first.bus == 2 && first.dry_gain == 0.03125f,
          "underrun trace: identifies stream, seek state, ring and routed gain");
    check(first.last_resync_dsp == (start_silent ? dsp_start : -1) && first.stream_start == clip_start &&
              first.resync_available == (start_silent ? 2048u : 0u) &&
              rows.back().last_resync_dsp == first.last_resync_dsp,
          "underrun trace: distinguishes completed worker promotion from ordinary start");
    check(last_sample && first.dsp_frame == dsp_start + 512 && first.clip_rate == 48000 && first.cursor == clip_start + 2048 &&
              first.missing_delta == 2 && first.missing == 2,
          "underrun trace: prefetch miss with the last output sample still present");
    check(rows[2].voice == first.voice && rows[2].dsp_frame == dsp_start + 1536 && rows[2].missing_delta == 1024 &&
              rows[2].missing == 2050 && rows[2].dry_gain == 0 && rows[3].dry_gain == first.dry_gain,
          "underrun trace: muted and resumed blocks retain voice and count clip frames");
}

void test_underrun_records() {
    check_underrun_records(false);
    check_underrun_records(true);
}

void test_stream_underrun() {
    std::printf("Underrun of a streamed clip (a disk that falls behind):\n");
    BankSpec spec;
    spec.samples = 60000;
    std::vector<int16_t> pcm;
    auto gated = std::make_shared<GatedBytes>(make_bank(spec, &pcm));
    gated->allowed = 0x3c + 8 + 4096 * 4;  // the header and 4096 frames, the prefill
    std::string err;
    ClipAudio::set_read_ahead(4096, 8 << 20);  // the header alone: the prefill reads the file
    auto clip = ClipAudio::load("gated", gated, LoadType::Streaming, &err);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    auto loop = ramp_clip("loop", 5000, 44100, 9);
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.frame_driven = false;
    Mixer m(cfg);
    Source a, b;
    a.clip = clip;
    b.clip = loop;
    b.loop = true;
    m.play(a, Mixer::When::AtDsp, 0.5);                            // frame 22050
    m.play(b, Mixer::When::AtDsp, 0.5 + double(spec.samples) / 44100);  // exactly at a's end
    check(wait_for([&] {
              return a.stream && a.stream->opened() && a.stream->available() >= 4096 && b.stream && b.stream->opened();
          }),
          "both scheduled streams open and prefill before 0.5 s");
    std::vector<float> out(size_t(22050 + 60000 + 10000) * 2);
    int64_t at = 0;
    auto render = [&](int64_t frames, bool wait_a) {
        for (int64_t k = 0; k < frames; k += 1024) {
            if (wait_a && at < 22050 + spec.samples)
                wait_for([&] { return a.stream->available() >= 1024 || a.stream->producer_done(); });
            m.render(&out[size_t(at) * 2], 1024);
            at += 1024;
        }
    };
    render(22528 + 10240, false);  // a starts at 22050, has 4096 frames, then starves
    check(m.stats().underruns > 0 && m.underrun_records().empty(), "underrun trace: off by default");
    gated->open_all = true;
    wait_for([&] { return a.stream->available() >= 8192 || a.stream->producer_done(); });
    render(int64_t(out.size() / 2) - at - 1024, true);
    const int64_t s0 = 22050;
    auto clip_l = [&](int64_t f) { return s16(pcm[size_t(2 * f)]); };
    bool head = true, tail = true, silent_gap = true;
    for (int64_t f = 0; f < 4096; f++) head &= out[size_t(2 * (s0 + f))] == clip_l(f);
    for (int64_t f = 4096; f < 10000; f++) silent_gap &= out[size_t(2 * (s0 + f))] == 0;
    for (int64_t f = 20000; f < spec.samples; f++) tail &= out[size_t(2 * (s0 + f))] == clip_l(f);
    check(head && silent_gap, "a plays its prefill, then silence while the stream has nothing");
    check(tail, "after the stream catches up, a plays clip frame t at its output frame s0 + t (no delay)");
    bool join = true;
    for (int64_t f = 0; f < 5000; f++) join &= out[size_t(2 * (s0 + spec.samples + f))] == s16(int(f + 9) % 30000 + 1);
    check(join && out[size_t(2 * (s0 + spec.samples - 1))] == clip_l(spec.samples - 1),
          "the loop scheduled at a's end still joins sample for sample (underruns counted: %llu)",
          (unsigned long long)m.stats().underruns.load());
}

void first_play_tests() {
    std::printf("First plays (the loader reads, the streamer opens, the voice waits):\n");
    BankSpec spec;
    spec.samples = 30000;
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
    // A deferred streaming clip on a gated "file": the opener counts the bank's opens and the threads they ran on.
    struct Opened {
        std::shared_ptr<GatedBytes> bytes;
        std::atomic<int> opens{0};
        std::atomic<bool> on_test_thread{false};
    };
    const std::thread::id test_thread = std::this_thread::get_id();
    auto deferred = [&](const char* name, Opened& o, bool fail = false) {
        return ClipAudio::deferred(name, LoadType::Streaming, 2, 44100, spec.samples,
                                   [&o, fail, test_thread](std::string* error, double*) -> std::shared_ptr<Bytes> {
                                       o.opens++;
                                       if (std::this_thread::get_id() == test_thread) o.on_test_thread = true;
                                       if (fail) {
                                           *error = "no such file (test)";
                                           return nullptr;
                                       }
                                       return o.bytes;
                                   });
    };
    {
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);  // allowed 0: every read waits for the gate
        auto clip = deferred("slow", o);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        check(rig.mixer.is_playing(s) && clip->state() == ClipAudio::State::Pending && !o.on_test_thread,
              "Play of a clip not read yet returns at once, reads nothing on its thread, and isPlaying is true");
        rig.run(8192);
        check(rig.first_sound() < 0 && rig.mixer.waiting() == 1 && rig.mixer.is_playing(s),
              "while its read waits for the disk the voice waits, silent (1 waiting), and isPlaying stays true");
        o.bytes->open_all = true;
        check(wait_for([&] { return clip->ready(); }), "the loader reads it once the disk answers");
        wait_for([&] { return s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        for (int b = 0; b < 36; b++) {
            wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        bool whole = s0 >= 8192 && s0 % 1024 == 0;
        for (int64_t f = 0; whole && f < spec.samples; f++) whole = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
        check(whole, "then it starts at a DSP block (output frame %lld) from the clip's first frame, whole",
              (long long)s0);
        check(o.opens == 1 && !o.on_test_thread && rig.mixer.stats().underruns.load() == 0,
              "its bank was opened once, on a worker thread, with no underrun");
        check(!rig.mixer.is_playing(s) && rig.mixer.waiting() == 0, "and isPlaying is false after it ended");
    }
    {
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);
        o.bytes->open_all = true;
        auto clip = deferred("scheduled", o);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s, Mixer::When::AtDsp, 0.5);  // frame 22050
        wait_for([&] { return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        for (int64_t k = 0; k < 22050 + 32000; k += 1024) {
            if (k >= 20480) wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == 22050;
        for (int64_t f = 0; exact && f < spec.samples; f++) exact = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
        check(exact, "PlayScheduled of a clip not read yet, its read done in time: it starts on its exact sample "
              "(%lld)", (long long)s0);
        int starts = 0;
        int64_t delay = -1;
        rig.mixer.take_starts(starts, delay);
        check(starts == 1 && delay == 0, "and its start delay is 0 (%d started, %lld frames)", starts, (long long)delay);
    }
    {
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);
        auto clip = deferred("late", o);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s, Mixer::When::AtDsp, 4096.0 / 44100);
        rig.run(10240);  // past its time, the read still waiting
        o.bytes->open_all = true;
        wait_for([&] { return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        for (int b = 0; b < 36; b++) {
            wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        const int64_t missed = s0 - 4096;
        bool synced = s0 == 10240 && missed == 6144 && missed < spec.samples;
        for (int64_t f = 0; synced && f < spec.samples - missed; f++)
            synced = rig.out[size_t(2 * (s0 + f))] == clip_l(missed + f);
        check(synced, "PlayScheduled whose read comes after its time: catches up phase-locked (output %lld -> clip %lld)",
              (long long)s0, (long long)missed);
    }
    {
        Opened o;
        auto clip = deferred("missing", o, true);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        check(rig.mixer.is_playing(s), "Play of a clip whose read will fail: isPlaying at first");
        wait_for([&] { return clip->state() == ClipAudio::State::Failed && s.stream && s.stream->settled(); });
        rig.run(4096);
        check(!rig.mixer.is_playing(s) && rig.first_sound() < 0 && rig.mixer.waiting() == 0,
              "then the voice ends, silent: isPlaying false");
        Source t;
        t.clip = clip;
        rig.mixer.play(t);
        check(!rig.mixer.is_playing(t) && o.opens == 1, "a later Play of it plays nothing and reads nothing again");
    }
    {
        // The read-ahead: header and the start of the sound in one read; the prefill needs no other.
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);
        o.bytes->allowed = 32 * 1024;  // the read-ahead only
        auto clip = deferred("ahead", o);
        check(clip->read() && clip->read_ahead_bytes() == 32 * 1024 - (0x3c + 8),
              "a streaming clip's read keeps the start of its sound (%llu bytes) with the header, in one read",
              (unsigned long long)clip->read_ahead_bytes());
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        wait_for([&] { return s.stream && s.stream->opened() && s.stream->available() >= 3072; });
        rig.run(4096);
        const int64_t s0 = rig.first_sound();
        bool head = s0 >= 0;
        for (int64_t f = 0; head && f < 3072 - s0; f++) head = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
        check(head, "its voice opens and plays its first frames from the read-ahead, the disk not answering");
        o.bytes->open_all = true;
    }
    {
        // Frame-driven runs read and open at the Play, on the caller's thread.
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);
        o.bytes->open_all = true;
        auto clip = deferred("frame-driven", o);
        Rig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        check(clip->ready() && o.on_test_thread, "frame-driven: the Play reads a deferred clip itself");
        rig.run(4096);
        check(rig.l(5) == clip_l(5) && rig.l(100) == clip_l(100), "and its voice starts at once");
    }
}

void first_play_review_tests() {
    std::printf("First plays, review fixes (radical#40):\n");
    BankSpec spec;
    spec.samples = 60000;
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    const uint64_t header = 0x3c + 8;
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };

    {
        // 1. A seek while it plays: the voice waits for its new stream, its cursor still, and goes on from
        // exactly the frame asked for.
        auto gated = std::make_shared<GatedBytes>(bank);
        gated->allowed = header + 30000 * 4;  // the new stream (at 40000) can't open until the gate opens
        std::string err;
        auto clip = ClipAudio::load("seek", gated, LoadType::Streaming, &err);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        wait_for([&] { return s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        rig.run(4096);
        const int64_t played = rig.first_sound();
        rig.mixer.set_position(s, 40000);
        const int64_t asked = rig.mixer.position(s);
        const size_t seek_at = rig.out.size() / 2;
        rig.run(3072);  // three blocks while the new stream waits for the disk
        bool silent = true;
        for (size_t i = seek_at; i < rig.out.size() / 2; i++) silent &= rig.out[2 * i] == 0;
        check(played >= 0 && silent && rig.mixer.position(s) == 40000 && asked == 40000 && rig.mixer.is_playing(s),
              "a seek of a voice that plays (to 40000): while its stream opens the voice is silent and still, "
              "position %lld, isPlaying", (long long)rig.mixer.position(s));
        gated->open_all = true;
        wait_for([&] { return s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        for (int b = 0; b < 8; b++) {
            wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        int64_t s1 = -1;
        for (size_t i = seek_at; i < rig.out.size() / 2 && s1 < 0; i++)
            if (rig.out[2 * i] != 0) s1 = int64_t(i);
        bool exact = s1 >= 0 && s1 % 1024 == 0;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (s1 + f))] == clip_l(40000 + f);
        check(exact, "then it goes on at a DSP block (%lld) from clip frame 40000 exactly, its first sample "
              "included", (long long)s1);
    }
    {
        // 1, frame-driven: the same seek lands on the next block.
        Rig rig(44100);
        auto c = ramp_clip("c", 20000, 44100, 0);
        Source s;
        s.clip = c;
        rig.mixer.play(s);
        rig.run(1024);
        rig.mixer.set_position(s, 15000);
        check(rig.mixer.position(s) == 15000, "frame-driven seek: position is the frame asked for at once");
        rig.run(1024);
        check(rig.l(1024) == s16(15001) && rig.l(2047) == s16(16024), "and the next block plays from it");
    }
    {
        // 3. A slow read of one clip's bank doesn't hold the refills of a clip in the same file.
        auto gate = std::make_shared<FileGate>();
        gate->bytes = bank;
        BankSpec bs;
        bs.samples = 2000;
        std::vector<uint8_t> other = make_bank(bs);
        const uint64_t off_b = gate->bytes.size();
        gate->bytes.insert(gate->bytes.end(), other.begin(), other.end());
        gate->lo = off_b;
        gate->hi = gate->bytes.size();
        auto file = std::make_shared<SharedFile>(std::make_unique<GatedFile>(gate),
                                                 [gate] { return std::make_unique<GatedFile>(gate); });
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // the header alone: A's refills read the file
        auto a = ClipAudio::load("a", std::make_shared<FileBytes>(file, 0, bank.size()), LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto b = ClipAudio::deferred("b", LoadType::CompressedInMemory, 2, 44100, 2000,
                                     [file, off_b, n = other.size()](std::string*, double*) -> std::shared_ptr<Bytes> {
                                         return std::make_shared<FileBytes>(file, off_b, n);
                                     });
        RtRig rig(44100);
        Source sa, sb;
        sa.clip = a;
        sb.clip = b;
        rig.mixer.play(sa);
        wait_for([&] { return sa.stream && sa.stream->opened() && sa.stream->available() >= 4096; });
        rig.mixer.play(sb);  // the loader's read of b's bank waits on the card
        const bool sb_stuck = wait_for([&] { return gate->waiting.load(); });
        for (int64_t k = 0; k < 44100; k += 1024) {
            wait_for([&] { return sa.stream->available() >= 1024 || sa.stream->producer_done(); });
            rig.run(1024);
        }
        bool whole = true;
        for (int64_t f = 0; whole && f < 44000; f++) whole = rig.l(f) == clip_l(f);
        check(sb_stuck && whole && rig.mixer.stats().underruns.load() == 0 && rig.mixer.is_playing(sb) &&
                  file->handles() >= 2,
              "a clip's bank read stuck on the card (%d handles, stuck=%d): another clip of the same file plays a "
              "second whole, 0 underruns",
              file->handles(), int(sb_stuck));
        gate->open = true;
    }
    {
        // 3. Twenty first plays whose opens read a slow disk don't starve a voice that plays:
        //    use deterministic HoldBytes barriers so slow open #0 is held while `a` drains below half,
        //    then verify `a` is topped up back above half before slow open #1 proceeds, and all 20 start
        //    with 0 underruns.
        std::string err;
        auto a = ClipAudio::load("a", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        std::vector<std::shared_ptr<ClipAudio>> slow;
        std::vector<std::shared_ptr<HoldBytes>> slow_bytes;
        BankSpec bs;
        bs.samples = 4000;  // within an open's first part: no refills of their own
        ClipAudio::set_read_ahead(4096, 8 << 20);
        for (int i = 0; i < 20; i++) {
            auto bytes = std::make_shared<HoldBytes>(make_bank(bs));
            auto c = ClipAudio::load("slow", bytes, LoadType::Streaming, &err);
            slow_bytes.push_back(bytes);
            slow.push_back(c);
        }
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        RtRig rig(44100);
        Source sa;
        sa.clip = a;
        sa.loop = true;
        rig.mixer.play(sa);
        wait_for([&] { return sa.stream && sa.stream->opened() && sa.stream->available() >= 20000; });
        rig.run(1024);
        // Gate slow open #0 and #1 deterministically: while #0 is held, drain `a` below half; when #0 is
        // released, streamer must top up `a` before entering #1's read.
        slow_bytes[0]->hold = true;
        slow_bytes[1]->hold = true;
        std::vector<Source> s(20);
        for (int i = 0; i < 20; i++) {
            s[size_t(i)].clip = slow[size_t(i)];
            rig.mixer.play(s[size_t(i)]);
        }
        const bool hit0 = slow_bytes[0]->wait_waiting();
        while (sa.stream->available() > 9000) rig.run(1024);
        const bool a_was_low = sa.stream->low();
        slow_bytes[0]->hold = false;
        const bool hit1 = slow_bytes[1]->wait_waiting();
        const bool a_refilled_before_1 = sa.stream->available() > 14000 && !sa.stream->low();
        slow_bytes[1]->hold = false;
        auto all_opened = [&] {
            for (const Source& x : s)
                if (!x.stream || !x.stream->opened()) return false;
            return true;
        };
        const bool opened_all = wait_for([&] {
            if (sa.stream->available() >= 4096) rig.run(1024);
            return all_opened();
        });
        wait_for([&] { return sa.stream->available() >= 2048; });
        rig.run(2048);
        int started = 0;
        int64_t delay = 0;
        rig.mixer.take_starts(started, delay);
        check(hit0 && a_was_low && hit1 && a_refilled_before_1 && opened_all &&
                  rig.mixer.stats().underruns.load() == 0 && started == 21,
              "20 first plays whose opens read a slow disk: the voice that plays is topped up between opens "
              "(low=%d refilled=%d), has 0 underruns (%llu), and all 20 start (%d)",
              int(a_was_low), int(a_refilled_before_1), (unsigned long long)rig.mixer.stats().underruns.load(),
              started - 1);
    }
    {
        // 3. A Stop before the stream opened: it is never opened.
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("stopped", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        rig.run(2048);
        rig.mixer.stop(s);
        Source t;
        t.clip = clip;
        rig.mixer.play(t);
        rig.mixer.play(t);  // played again: the first of these two is gone too
        rig.run(1024);
        int reads = 0, opens = 0;
        double secs = 0;
        rig.mixer.take_worker(reads, opens, secs);
        gated->open_all = true;
        wait_for([&] { return clip->ready() && t.stream && t.stream->opened(); });
        rig.run(2048);
        int reads2 = 0, opens2 = 0;
        rig.mixer.take_worker(reads2, opens2, secs);
        check(opens + opens2 == 1 && rig.mixer.is_playing(t) && !rig.mixer.is_playing(s),
              "Play, Stop, Play, Play before the clip is read: only the last voice's stream is opened (%d opened)",
              opens + opens2);
    }
    {
        // 4. A loop whose reads fail: the voice ends rather than play silence for ever.
        for (bool realtime : {false, true}) {
            auto bytes = std::make_shared<LoggedBytes>(bank);
            std::string err;
            ClipAudio::set_read_ahead(4096, 8 << 20);
            auto clip = ClipAudio::load("failing", bytes, LoadType::Streaming, &err);
            ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
            bytes->fail_past = header + 10000 * 4;  // reads past frame 10000 fail
            Source s;
            s.clip = clip;
            s.loop = true;
            bool ended = false;
            if (realtime) {
                RtRig rig(44100);
                rig.mixer.play(s);
                wait_for([&] { return s.stream && s.stream->opened(); });
                for (int b = 0; b < 64 && rig.mixer.is_playing(s); b++) {
                    wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
                    rig.run(1024);
                }
                ended = !rig.mixer.is_playing(s);
            } else {
                Rig rig(44100);
                rig.mixer.play(s);
                rig.run(44100);
                ended = !rig.mixer.is_playing(s);
            }
            check(ended, "%s: a looping voice whose stream's reads fail ends (isPlaying false)",
                  realtime ? "real-time" : "frame-driven");
        }
    }
    {
        // 6. A read across the end of the read-ahead takes the kept part from memory, and only the rest from disk.
        auto bytes = std::make_shared<LoggedBytes>(bank);
        std::string err;
        ClipAudio::set_read_ahead(32769, 8 << 20);  // keeps 32701 bytes: frame 8175 straddles the end
        auto clip = ClipAudio::load("boundary", bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        const uint64_t kept = clip ? clip->read_ahead_bytes() : 0;
        bytes->reads.clear();
        std::unique_ptr<Decoder> d = clip ? clip->open(0) : nullptr;
        std::vector<float> out(16384 * 2);
        const int64_t got = d ? d->read(out.data(), 16384) : 0;
        bool exact = got == 16384;
        for (int64_t f = 0; exact && f < got; f++) exact = out[size_t(2 * f)] == clip_l(f);
        const bool one = bytes->reads.size() == 1 && bytes->reads[0].offset == header + kept &&
                         bytes->reads[0].len == 16384 * 4 - kept;
        check(kept == 32701 && exact && one,
              "16384 frames across the read-ahead's end (%llu bytes kept): one disk read, of the %llu bytes after it, "
              "at bank offset %llu", (unsigned long long)kept,
              (unsigned long long)(bytes->reads.empty() ? 0 : bytes->reads[0].len),
              (unsigned long long)(bytes->reads.empty() ? 0 : bytes->reads[0].offset));
    }
    {
        // The budget: a clip whose part doesn't fit keeps none; a freed clip's part is given back.
        std::string err;
        ClipAudio::set_read_ahead(32 * 1024, 40000);
        auto c1 = ClipAudio::load("c1", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        auto c2 = ClipAudio::load("c2", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        const uint64_t k1 = c1->read_ahead_bytes(), k2 = c2->read_ahead_bytes();
        c1.reset();
        auto c3 = ClipAudio::load("c3", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        const uint64_t k3 = c3->read_ahead_bytes();
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        check(k1 > 0 && k2 == 0 && k3 == k1, "a full read-ahead budget: the next clip keeps none (%llu, %llu); a freed "
              "clip's room goes to a later one (%llu)", (unsigned long long)k1, (unsigned long long)k2,
              (unsigned long long)k3);
    }
    {
        // 7. A clip kept in memory is the bank as read: no second copy.
        auto bytes = std::make_shared<LoggedBytes>(bank);
        std::string err;
        auto clip = ClipAudio::load("in memory", bytes, LoadType::CompressedInMemory, &err);
        const bool one = bytes->reads.size() == 1 && bytes->reads[0].len == bank.size();
        check(clip && one && clip->memory_data() == static_cast<uint8_t*>(bytes->reads[0].dst) + header &&
                  clip->memory_bytes() == uint64_t(spec.samples) * 4,
              "a clip kept in memory reads its bank once, and its sound is that buffer, not a copy");
        // Read by the loader: in pieces of 256 KiB, with a wait between them.
        BankSpec big;
        big.samples = 300000;  // 1.2 MB
        std::vector<int16_t> big_pcm;
        auto big_bytes = std::make_shared<LoggedBytes>(make_bank(big, &big_pcm));
        auto deferred = ClipAudio::deferred("big", LoadType::DecompressOnLoad, 2, 44100, big.samples,
                                            [big_bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return big_bytes; });
        int yields = 0;
        const bool ok = deferred->read(nullptr, [&] { yields++; });
        const bool same = ok && deferred->memory_data() && deferred->memory_bytes() == big_pcm.size() * 2 &&
                          std::memcmp(deferred->memory_data(), big_pcm.data(), big_pcm.size() * 2) == 0;
        check(same && yields == int(big_bytes->reads.size()) - 1 && big_bytes->reads.size() == 5 &&
                  deferred->memory_data() == static_cast<uint8_t*>(big_bytes->reads[0].dst) + header,
              "a 1.2 MB bank read with waits between reads: %d reads of up to 256 KiB, %d waits, one buffer",
              int(big_bytes->reads.size()), yields);
    }
    {
        // 9. A clip whose AudioClip declares 0 channels and no length plays by its bank's format, from its preset
        // position; while it waits, it reports that position.
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("undeclared", LoadType::Streaming, 0, 44100, 0,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.set_position(s, 5000);  // timeSamples before Play
        rig.mixer.play(s);
        const int64_t p0 = rig.mixer.position(s);
        rig.run(3072);
        const int64_t p1 = rig.mixer.position(s);
        rig.mixer.set_position(s, 7000);  // a seek while it waits
        rig.run(1024);
        const int64_t p2 = rig.mixer.position(s);
        check(rig.mixer.is_playing(s) && p0 == 5000 && p1 == 5000 && p2 == 7000 && rig.first_sound() < 0,
              "a voice waiting for its clip's read reports its preset position (%lld, %lld), and a seek's (%lld)",
              (long long)p0, (long long)p1, (long long)p2);
        gated->open_all = true;
        wait_for([&] { return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        for (int b = 0; b < 8; b++) {
            wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        bool exact = s0 >= 0;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (s0 + f))] == clip_l(7000 + f);
        check(exact && rig.mixer.position(s) > 7000,
              "a clip declared with 0 channels and no length plays by its bank (2 ch), from frame 7000 exactly");
    }
    {
        // 9b. Explicit seek while waiting on a deferred long (>= 10 s non-looping) clip (CompressedInMemory,
        //     DecompressOnLoad, Streaming): starts at the exact sought frame rather than skipping pre-seek elapsed
        //     time or discarding a near-end seek.
        BankSpec long_spec;
        long_spec.samples = 441000;  // 10.0 s @ 44100 Hz (at the >= 10 s non-looping catch-up threshold)
        std::vector<int16_t> long_pcm;
        const std::vector<uint8_t> long_bank = make_bank(long_spec, &long_pcm);
        auto long_l = [&](int64_t f) { return float(long_pcm[size_t(2 * f)]) / 32768.0f; };
        struct SeekCase {
            LoadType load_type;
            const char* label;
            int64_t seek_frame;
            int64_t check_frames;
        };
        const SeekCase cases[] = {
            {LoadType::CompressedInMemory, "CompressedInMemory", 7000, 4096},
            {LoadType::CompressedInMemory, "CompressedInMemory", 438800, 2200},
            {LoadType::DecompressOnLoad, "DecompressOnLoad", 7000, 4096},
            {LoadType::DecompressOnLoad, "DecompressOnLoad", 438800, 2200},
            {LoadType::Streaming, "Streaming", 7000, 4096},
            {LoadType::Streaming, "Streaming", 438800, 2200},
        };
        for (const SeekCase& sc : cases) {
            auto gated = std::make_shared<GatedBytes>(long_bank);
            auto clip = ClipAudio::deferred(
                std::string("seek_wait_2s_") + sc.label + "_" + std::to_string(sc.seek_frame), sc.load_type, 2, 44100,
                long_spec.samples, [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
            RtRig rig(44100);
            Source s;
            s.clip = clip;
            rig.mixer.play(s);
            rig.run(3072);  // 3 blocked blocks before explicit seek
            rig.mixer.set_position(s, sc.seek_frame);
            rig.run(2048);  // 2 more blocked blocks after explicit seek (still gated)
            check(rig.mixer.is_playing(s) && rig.mixer.position(s) == sc.seek_frame && rig.first_sound() < 0,
                  "seek while waiting (%s, frame %lld): still alive at sought position before open", sc.label,
                  (long long)sc.seek_frame);
            gated->open_all = true;
            const bool opened = wait_for([&] {
                return clip->ready() && s.stream && s.stream->opened() &&
                       (s.stream->available() >= size_t(std::min<int64_t>(sc.check_frames, 4096)) ||
                        s.stream->producer_done());
            });
            check(opened, "seek while waiting (%s, frame %lld): stream opened after gate release", sc.label,
                  (long long)sc.seek_frame);
            bool blocks_ready = true;
            for (int b = 0; b < 6; b++) {
                if (s.stream->streamer_filled()) {
                    blocks_ready &= wait_for([&] {
                        return s.stream->available() >= 1024 || s.stream->producer_done();
                    });
                }
                rig.run(1024);
            }
            const int64_t s0 = rig.first_sound();
            bool exact = opened && blocks_ready && s0 == 5120 && s.stream->first_frame() == sc.seek_frame;
            for (int64_t f = 0; exact && f < sc.check_frames; f++)
                exact = rig.out[size_t(2 * (s0 + f))] == long_l(sc.seek_frame + f);
            check(exact,
                  "seek while waiting (%s, 2 s clip -> frame %lld): starts at exact sought frame without catch-up "
                  "skip or discard (s0=%lld first=%lld)",
                  sc.label, (long long)sc.seek_frame, (long long)s0, (long long)s.stream->first_frame());
            rig.mixer.stop(s);
            rig.mixer.stop_workers();
        }
        // 9c. Scheduled playback + pause + pre-start explicit seek: preserves paused_at across SetStream so
        //     unpausing shifts the scheduled start by the full pause duration (8192 + (6144 - 1024) = 13312).
        {
            auto gated = std::make_shared<GatedBytes>(long_bank);
            auto clip = ClipAudio::deferred(
                "seek_scheduled_pause_2s", LoadType::CompressedInMemory, 2, 44100, long_spec.samples,
                [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
            RtRig rig(44100);
            Source s;
            s.clip = clip;
            const double start_sec = 8192.0 / 44100.0;
            rig.mixer.play(s, Mixer::When::AtDsp, start_sec);
            rig.run(1024);                 // clock = 1024
            rig.mixer.pause(s);            // paused_at = 1024
            rig.run(3072);                 // clock = 4096 (3072 paused frames elapsed)
            rig.mixer.set_position(s, 7000);
            rig.run(2048);                 // clock = 6144 (5120 total paused frames)
            rig.mixer.unpause(s);          // start_at shifts to 8192 + 5120 = 13312
            gated->open_all = true;
            const bool opened = wait_for([&] {
                return clip->ready() && s.stream && s.stream->opened() &&
                       (s.stream->available() >= 4096 || s.stream->producer_done());
            });
            check(opened, "scheduled+pause+seek: stream opened after gate release");
            for (int b = 0; b < 10; b++) {
                if (s.stream && s.stream->streamer_filled()) {
                    check(wait_for([&] {
                              return s.stream->available() >= 1024 || s.stream->producer_done();
                          }),
                          "scheduled+pause+seek: worker refilled block %d", b);
                }
                rig.run(1024);
            }
            const int64_t s0 = rig.first_sound();
            bool exact = opened && s0 == 13312 && s.stream->first_frame() == 7000;
            for (int64_t f = 0; exact && f < 2048; f++)
                exact = rig.out[size_t(2 * (s0 + f))] == long_l(7000 + f);
            check(exact,
                  "scheduled+pause+seek: starts at 13312 with sought frame 7000 (s0=%lld first=%lld)",
                  (long long)s0, (long long)s.stream->first_frame());
            rig.mixer.stop(s);
            rig.mixer.stop_workers();
        }
    }
}

// --- Priming (preloadAudioData; mixer.h, "Priming") and opening from memory ----------------------------------

void start_record_tests() {
    std::printf("Start records, review fixes (radical#42):\n");
    auto clip = ramp_clip("short", 300, 44100, 1);
    {
        // PlayScheduled, then SetScheduledStartTime later: the delay is from the new time, not the first one.
        Rig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s, Mixer::When::AtDsp, 2048.0 / 44100.0);
        rig.mixer.set_scheduled_start(s, 8192.0 / 44100.0);
        rig.run(12 * 1024);
        const auto& recs = rig.mixer.start_records();
        const double d = recs.empty() ? -1 : recs[0].delay_seconds * 44100.0;
        const double due = recs.empty() ? -1 : recs[0].due * 44100.0;
        check(recs.size() == 1 && d >= 0 && d < 1024 && due == 8192 && recs[0].scheduled,
              "PlayScheduled at frame 2048 moved to 8192: due %.0f, delay %.0f frames (less than a block)", due, d);
    }
    {
        // 1,100 voices start in one block, with no collect() between: the ring holds 1,024 delays. The rest are
        // counted as lost, and their plays as sounded, not as never sounded.
        Rig rig(44100, 32, 2048);
        std::vector<Source> srcs(1100);
        for (Source& s : srcs) {
            s.clip = clip;
            rig.mixer.play(s, Mixer::When::AtDsp, 2048.0 / 44100.0);
        }
        std::vector<float> out(4096 * 2);
        rig.mixer.render(out.data(), 4096);  // no collect(): the mixer's ring fills
        rig.mixer.collect();
        const auto& recs = rig.mixer.start_records();
        size_t with_delay = 0, sounded = 0;
        for (size_t i = 0; i < recs.size(); i++) {
            with_delay += recs[i].delay_seconds >= 0;
            sounded += rig.mixer.start_sounded(i);
        }
        check(recs.size() == 1100 && with_delay == 1024 && sounded == 1100 && rig.mixer.start_delays_lost() == 76,
              "1,100 starts in a block: %llu delays handed back, %llu lost (counted), %llu sounded",
              (unsigned long long)with_delay, (unsigned long long)rig.mixer.start_delays_lost(), (unsigned long long)sounded);
    }
    {
        // Past the records' cap, plays are counted, not recorded.
        Rig rig(44100);
        rig.mixer.set_start_record_cap(10);
        Source s;
        s.clip = clip;
        for (int i = 0; i < 15; i++) {
            rig.mixer.play(s);
            rig.run(1024);
        }
        check(rig.mixer.start_records().size() == 10 && rig.mixer.starts_unrecorded() == 5,
              "a cap of 10 records and 15 plays: %llu recorded, %llu counted past it",
              (unsigned long long)rig.mixer.start_records().size(),
              (unsigned long long)rig.mixer.starts_unrecorded());
    }
}

// --- Audio review fixes (findings 1-4) ---------------------------------------------------------------------

// Same as make_vorbis_bank, except the first `quiet` frames are near-silence (small packets) and the rest
// loud noise (much larger packets): a decoder opened on the quiet start grows its packet buffer later.
std::vector<uint8_t> make_vorbis_quiet_then_loud(int64_t samples, int64_t quiet) {
    static std::mutex cache_mu;
    static std::map<std::pair<int64_t, int64_t>, std::vector<uint8_t>> cache;
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        auto it = cache.find({samples, quiet});
        if (it != cache.end()) return it->second;
    }
    auto put32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
    };
    vorbis_info vi;
    vorbis_info_init(&vi);
    vorbis_encode_init_vbr(&vi, 2, 44100, 1.0f);
    vorbis_comment vc;
    vorbis_comment_init(&vc);
    vorbis_dsp_state vd;
    vorbis_analysis_init(&vd, &vi);
    vorbis_block vb;
    vorbis_block_init(&vd, &vb);
    ogg_packet id, comment, setup;
    vorbis_analysis_headerout(&vd, &vc, &id, &comment, &setup);
    const uint32_t crc = crc32(setup.packet, size_t(setup.bytes));
    std::vector<uint8_t> data;
    auto drain = [&] {
        while (vorbis_analysis_blockout(&vd, &vb) == 1) {
            vorbis_analysis(&vb, nullptr);
            vorbis_bitrate_addblock(&vb);
            ogg_packet op;
            while (vorbis_bitrate_flushpacket(&vd, &op)) {
                data.push_back(uint8_t(op.bytes & 0xff));
                data.push_back(uint8_t(op.bytes >> 8));
                data.insert(data.end(), op.packet, op.packet + op.bytes);
            }
        }
    };
    uint32_t rng = 54321;
    for (int64_t at = 0; at < samples; at += 1024) {
        const int n = int(std::min<int64_t>(1024, samples - at));
        float** buf = vorbis_analysis_buffer(&vd, n);
        for (int i = 0; i < n; i++) {
            float l, r;
            if (at + i < quiet) {
                l = r = 0.001f * float(std::sin(2 * kPi * 440.0 * double(at + i) / 44100.0));
            } else {
                rng = rng * 1664525u + 1013904223u;
                l = float(int32_t(rng)) / 2147483648.0f * 0.9f;
                rng = rng * 1664525u + 1013904223u;
                r = float(int32_t(rng)) / 2147483648.0f * 0.9f;
            }
            buf[0][i] = l;
            buf[1][i] = r;
        }
        vorbis_analysis_wrote(&vd, n);
        drain();
    }
    vorbis_analysis_wrote(&vd, 0);
    drain();
    vorbis_block_clear(&vb);
    vorbis_dsp_clear(&vd);
    vorbis_comment_clear(&vc);
    vorbis_info_clear(&vi);
    std::vector<uint8_t> sh;
    const uint64_t packed = 1ull | 8ull << 1 | 1ull << 5 | uint64_t(samples) << 34;
    put32(sh, uint32_t(packed));
    put32(sh, uint32_t(packed >> 32));
    put32(sh, 0u | 8u << 1 | 11u << 25);
    put32(sh, crc);
    put32(sh, 0);
    std::vector<uint8_t> bank = {'F', 'S', 'B', '5'};
    put32(bank, 1);
    put32(bank, 1);
    put32(bank, uint32_t(sh.size()));
    put32(bank, 0);
    put32(bank, uint32_t(data.size()));
    put32(bank, uint32_t(Codec::Vorbis));
    bank.resize(0x3c, 0);
    bank.insert(bank.end(), sh.begin(), sh.end());
    bank.insert(bank.end(), data.begin(), data.end());
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        cache.emplace(std::make_pair(samples, quiet), bank);
    }
    return bank;
}

void test_mixer_thread_no_alloc_destroy() {
    // 1a. Commands hold shared_ptr<SourceShared>: destroying a Source after queueing a command must not
    // run delete on the mixer thread during render(); collect() frees it on the main thread.
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.frame_driven = false;
    Mixer m(cfg);
    std::weak_ptr<SourceShared> weak;
    {
        Source s;
        weak = s.shared;
        m.update_params(s);  // Command holds the last shared_ptr<SourceShared> once s leaves scope
    }
    std::vector<float> buf(1024 * 2);
    uint64_t allocs = 0, frees = 0;
    {
        TrackHeap th;
        m.render(buf.data(), 1024);  // applies the command
        m.render(buf.data(), 1024);  // hands the applied batch back to retired_
        allocs = th.allocs();
        frees = th.frees();
    }
    const bool alive_after_render = !weak.expired();
    m.collect();
    const bool freed_by_collect = weak.expired();
    check(alive_after_render && freed_by_collect && allocs == 0 && frees == 0,
          "1a: Command's SourceShared survives render() (alive=%d, allocs=%llu, frees=%llu) and is freed by collect() (%d)",
          int(alive_after_render), (unsigned long long)allocs, (unsigned long long)frees, int(freed_by_collect));
}

void test_unreferenced_streams_freed_by_worker() {
    // A finished stream that only the mixer's list still holds is freed by the worker that owns it, not by collect() on
    // the main thread: its decoder and ring can be seconds of audio, a long free on a console.
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.frame_driven = false;
    Mixer m(cfg);
    auto clip = ramp_clip("short", 300, 44100, 1);
    Source s;
    m.set_clip(s, clip);
    m.play(s);
    std::weak_ptr<Stream> weak = s.stream;
    std::vector<float> buf(1024 * 2);
    // Until the voice has ended and collect() has deleted it (it held the stream too): the mixer's list and the
    // source are the last holders.
    const bool ended = wait_for([&] {
        m.render(buf.data(), 1024);
        m.collect();
        return !m.is_playing(s) && weak.use_count() <= 2;
    });
    m.set_clip(s, nullptr);  // the source lets go of the finished stream: only the mixer's list holds it now
    const bool freed = wait_for([&] { return weak.expired(); });  // no collect() meanwhile
    check(ended && freed, "a finished stream nothing holds is freed by its worker without collect() (ended=%d, freed=%d)",
          int(ended), int(freed));
}

void test_mixer_thread_no_alloc_voice_finish() {
    // 1b. More than 1,024 voices finishing between collect() calls must not allocate on the mixer thread.
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.real_voices = 32;
    cfg.virtual_voices = 2048;
    cfg.frame_driven = false;
    Mixer m(cfg);
    std::atomic<int> opened{0};
    m.set_open_hook([&](const OpenTimes& o) {
        if (!o.clip_read) opened.fetch_add(1, std::memory_order_release);
    });
    auto clip = ramp_clip("tiny", 100, 44100, 1);
    Source s;
    for (int i = 0; i < 1500; i++) m.play_one_shot(s, clip, 0.01f);
    // Wait deterministically for the worker to open all 1,500 streams so every voice runs and finishes.
    wait_for([&] { return opened.load(std::memory_order_acquire) == 1500; });
    std::vector<float> buf(1024 * 2);
    uint64_t allocs = 0, frees = 0;
    {
        TrackHeap th;
        for (int b = 0; b < 4; b++) m.render(buf.data(), 1024);
        allocs = th.allocs();
        frees = th.frees();
    }
    const uint64_t ended = m.stats().voices_ended.load();
    m.collect();
    check(ended == 1500 && allocs == 0 && frees == 0,
          "1b: 1,500 voices finish without collect(): %llu ended, %llu allocs and %llu frees on the mixer thread",
          (unsigned long long)ended, (unsigned long long)allocs, (unsigned long long)frees);
}

void test_compressed_in_memory_vorbis_no_alloc() {
    // 1c. CompressedInMemory Vorbis decodes on the streamer thread, not on the mixer thread:
    // render() does 0 heap allocations even when later packets are much larger than the quiet start,
    // and the mix still matches the decoded reference with 0 underruns.
    const int64_t samples = 44100;
    const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(samples, 6000);
    std::string err;
    auto clip = ClipAudio::load("vorbis-mem", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
    const std::vector<float> ref = clip ? decode_all(*clip, 0) : std::vector<float>();
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.frame_driven = false;
    Mixer m(cfg);
    Source s;
    s.clip = clip;
    m.play(s);
    wait_for([&] { return s.stream && s.stream->opened() && s.stream->available() >= 4096; });
    std::vector<float> out(size_t(samples + 4096) * 2);
    uint64_t allocs = 0, frees = 0;
    for (int64_t at = 0; at < samples; at += 1024) {
        wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
        {
            TrackHeap th;
            m.render(&out[size_t(at) * 2], 1024);
            allocs += th.allocs();
            frees += th.frees();
        }
        m.collect();
    }
    double worst = 0;
    for (int64_t i = 0; i < samples * 2 && size_t(i) < ref.size(); i++)
        worst = std::max(worst, double(std::fabs(out[size_t(i)] - ref[size_t(i)])));
    check(clip && allocs == 0 && frees == 0 && m.stats().underruns.load() == 0 && worst == 0,
          "1c: CompressedInMemory Vorbis: %llu allocs, %llu frees on mixer thread; %llu underruns, max diff %.3g",
          (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)m.stats().underruns.load(), worst);
}

void test_loader_to_streamer_handoff() {
    // 3a. Loader-to-streamer handoff: a wake-up during a pass is kept (platform::WakeSignal), so none is lost.
    {
        BankSpec spec;
        spec.samples = 10000;
        const std::vector<uint8_t> bank = make_bank(spec);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        // Use a long idle timeout so any lost loader->streamer wakeup triggers an idle timeout instead
        // of depending on wall-clock scheduling latency under parallel test load.
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.block = 1024;
        cfg.frame_driven = false;
        cfg.worker_idle_ms = 500;
        Mixer m(cfg);
        std::mutex cv_mu;
        std::condition_variable cv;
        int opened_count = 0;
        m.set_open_hook([&](const OpenTimes& o) {
            if (o.clip_read) return;
            {
                std::lock_guard<std::mutex> lock(cv_mu);
                opened_count++;
            }
            cv.notify_one();
        });
        const double t0 = now_seconds();
        int opened_all = 0;
        for (int i = 0; i < 30; i++) {
            auto bytes = std::make_shared<LoggedBytes>(bank);
            auto clip = ClipAudio::deferred("fast", LoadType::Streaming, 2, 44100, spec.samples,
                                            [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; });
            Source s;
            s.clip = clip;
            const int want = i + 1;
            m.play(s);
            {
                std::unique_lock<std::mutex> lock(cv_mu);
                cv.wait_for(lock, std::chrono::seconds(5), [&] { return opened_count >= want; });
            }
            opened_all += s.stream && s.stream->opened();
            m.stop(s);
        }
        const double ms = (now_seconds() - t0) * 1000.0;
        const uint64_t timeouts = m.streamer_idle_timeouts();
        check(opened_all == 30 && timeouts == 0,
              "3a: 30 sequential deferred plays wake streamer promptly (%d opened in %.1f ms, %llu idle timeouts)",
              opened_all, ms, (unsigned long long)timeouts);
    }

    // 3b. Recheck cancelled before open_on_streamer after top-ups that took time (with low == false so the
    // old code didn't skip opening).
    {
        BankSpec spec;
        spec.samples = 60000;
        const std::vector<uint8_t> bank = make_bank(spec);
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // header alone so opens and refills read the file
        auto a1_bytes = std::make_shared<HoldBytes>(bank);
        auto a2_bytes = std::make_shared<HoldBytes>(bank);
        auto b_bytes = std::make_shared<LoggedBytes>(bank);
        auto a1 = ClipAudio::load("a1", a1_bytes, LoadType::Streaming, &err);
        auto a2 = ClipAudio::load("a2", a2_bytes, LoadType::Streaming, &err);
        auto b = ClipAudio::load("b", b_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        const size_t b_reads_after_load = b_bytes->reads.size();
        RtRig rig(44100);
        std::atomic<int> b_opens{0};
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (!o.clip_read && o.clip == b.get()) b_opens++;
        });
        Source sa1, sa2, sb;
        sa1.clip = a1;
        sa1.loop = true;
        sa2.clip = a2;
        sa2.loop = true;
        sb.clip = b;
        rig.mixer.play(sa1);
        rig.mixer.play(sa2);
        // Wait deterministically for both rings to fill (~20,480 frames, which proves topped_up = true
        // since initial open prefills only 4,096 frames).
        wait_for([&] {
            return sa1.stream && sa1.stream->opened() && sa1.stream->available() > 20000 &&
                   sa2.stream && sa2.stream->opened() && sa2.stream->available() > 20000;
        });
        // Pause a2 so it stays full during pass 1; hold a1 and drain 6 blocks so a1 blocks in pass 1's fill().
        rig.mixer.pause(sa2);
        a1_bytes->hold = true;
        for (int i = 0; i < 6; i++) render_block(rig);
        wait_for([&] { return a1_bytes->waiting.load(); });
        // Now pass 1 is blocked inside a1->fill() (a2 is full, b isn't queued yet).
        // Pause a1, unpause a2, drain 12 blocks from a2 (~9,762 frames left: low() so a2 is in `urgent`,
        // and after one 8192-frame refill it has ~17,954 frames: !low() && !critical()), hold a2, and queue b.
        rig.mixer.pause(sa1);
        rig.mixer.unpause(sa2);
        a2_bytes->hold = true;
        for (int i = 0; i < 12; i++) render_block(rig);
        rig.mixer.play(sb);
        // Release pass 1: pass 2 now snapshots BOTH a2 (in `urgent`) and b (in `opening`),
        // then blocks inside a2->fill().
        a1_bytes->hold = false;
        wait_for([&] { return a2_bytes->waiting.load(); });
        // Cancel b while pass 2 is inside a2's urgent top-up (which ends with !low && !critical).
        rig.mixer.stop(sb);
        a2_bytes->hold = false;
        // Wait for pass 2's top-up of a2 to finish (ring refilled past 15,000 frames) and streamer to settle.
        wait_for([&] { return sa2.stream && sa2.stream->available() > 15000; });
        rig.mixer.stop_workers();
        check(a2_bytes->waiting.load() && b_opens.load() == 0 && b_bytes->reads.size() == b_reads_after_load,
              "3b: stream cancelled during urgent top-ups is never opened (opens=%d, extra reads=%llu)", b_opens.load(),
              (unsigned long long)(b_bytes->reads.size() - b_reads_after_load));
    }

    // 3c. When the loader finishes a live Play's clip whose start is cached, it sets cached_pending_ so
    // the new voice opens before top-ups of older streams already >= half full.
    {
        BankSpec spec;
        spec.samples = 60000;
        const std::vector<uint8_t> bank = make_bank(spec);
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // a1/a2 refills hit the file
        auto a1_bytes = std::make_shared<HoldBytes>(bank);
        auto a2_bytes = std::make_shared<HoldBytes>(bank);
        auto a1 = ClipAudio::load("a1", a1_bytes, LoadType::Streaming, &err);
        auto a2 = ClipAudio::load("a2", a2_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);  // c keeps 32 KiB read-ahead (start_cached once read)
        auto c_bytes = std::make_shared<HoldBytes>(bank);
        c_bytes->hold = true;
        auto c = ClipAudio::deferred("c", LoadType::Streaming, 2, 44100, spec.samples,
                                     [c_bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return c_bytes; });
        RtRig rig(44100);
        Source sa1, sa2, sc;
        sa1.clip = a1;
        sa1.loop = true;
        sa2.clip = a2;
        sa2.loop = true;
        sc.clip = c;
        rig.mixer.play(sa1);
        rig.mixer.play(sa2);
        wait_for([&] {
            return sa1.stream && sa1.stream->opened() && sa1.stream->available() > 20000 &&
                   sa2.stream && sa2.stream->opened() && sa2.stream->available() > 20000;
        });
        // Play c so the streamer hands it to the loader (which blocks on c_bytes->hold).
        rig.mixer.play(sc);
        wait_for([&] { return c_bytes->waiting.load(); });
        // Drain a1 1 block more than a2 so both are >= half full (in `rest`) and a1 ALWAYS sorts before a2.
        a1_bytes->waiting = false;
        a1_bytes->hold = true;
        rig.mixer.pause(sa2);
        render_block(rig);
        rig.mixer.unpause(sa2);
        for (int i = 0; i < 6; i++) render_block(rig);
        wait_for([&] { return a1_bytes->waiting.load(); });
        // Now streamer_ is blocked inside a1->fill(). Hold a2 as a barrier so if streamer_ ran a2's
        // top-up before opening c, sc would block on a2_bytes->hold instead of opening first.
        a2_bytes->waiting = false;
        a2_bytes->hold = true;
        // Let c finish loading while the streamer is blocked in a1's top-up, and wait until loader sets cached_pending_.
        c_bytes->hold = false;
        wait_for([&] { return c->ready() && rig.mixer.cached_pending_for_test(); });
        a1_bytes->hold = false;
        // Because a2_bytes->hold is still true, streamer_ would block inside a2's top-up before reaching
        // the next pass if it didn't service cached_pending_ first. Observing sc.stream->opened() while a2
        // is still held therefore proves deterministically that c opened before a2's rest top-up.
        const bool opened_before_a2 = wait_for([&] { return sc.stream && sc.stream->opened(); });
        // Confirm streamer_ actually entered a2's held top-up afterwards so the barrier wasn't vacuous.
        const bool a2_hit_barrier = wait_for([&] { return a2_bytes->waiting.load(); });
        a2_bytes->hold = false;
        check(opened_before_a2 && a2_hit_barrier,
              "3c: loader finishing a live Play's cached clip wakes cached_pending_ before rest top-up (opened=%d, "
              "a2_barrier=%d)",
              int(opened_before_a2), int(a2_hit_barrier));
    }
}

void test_worker_thread_log_cleanup() {
    // 6b. worker_thread_logs removes thread ids when worker threads exit (including mem_worker_).
    const size_t before = worker_thread_count();
    // Resident PCM opens on the main thread. Compressed Vorbis starts the memory worker.
    auto bank = make_vorbis_quiet_then_loud(44100, 6000);
    std::string err;
    auto c = ClipAudio::load("worker-cleanup", std::make_shared<MemoryBytes>(bank), LoadType::CompressedInMemory, &err);
    {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = false;
        Mixer m(cfg);
        Source s;
        s.clip = c;
        m.play(s);  // starts mem_worker_ alongside streamer_ and loader_
        check(wait_for([&] { return worker_thread_count() >= before + 3; }),
              "6b: streamer, loader and memory worker all registered");
    }
    const size_t after = worker_thread_count();
    check(before == 0 && after == 0,
          "6b: worker thread log registry cleans up exited threads including mem_worker (before=%llu, after=%llu)",
          (unsigned long long)before, (unsigned long long)after);
}

void test_mixer_thread_no_alloc_voice_burst() {
    // R1. Voice bursts well above the default 512 virtual-voice limit (one-shots, paused, scheduled,
    // and unopened voices) must never allocate or free on the mixer thread during render().
    auto clip = ramp_clip("burst", 20000, 44100, 1);
    // R1a: 700 one-shots with default virtual_voices = 512.
    {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = true;
        Mixer m(cfg);
        Source s;
        for (int i = 0; i < 700; i++) m.play_one_shot(s, clip, 0.01f);
        std::vector<float> buf(1024 * 2);
        uint64_t allocs = 0, frees = 0;
        {
            TrackHeap th;
            m.render(buf.data(), 1024);
            m.render(buf.data(), 1024);
            allocs = th.allocs();
            frees = th.frees();
        }
        const uint64_t stolen = m.stats().stolen.load();
        m.collect();
        check(allocs == 0 && frees == 0 && stolen >= 700 - 512,
              "R1a: 700 one-shots with 512 virtual voices: %llu allocs, %llu frees, %llu stolen",
              (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)stolen);
    }
    // R1b: 700 paused voices with default virtual_voices = 512.
    {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = true;
        Mixer m(cfg);
        std::vector<Source> srcs(700);
        for (Source& s : srcs) {
            s.clip = clip;
            m.play(s);
            m.pause(s);
        }
        std::vector<float> buf(1024 * 2);
        uint64_t allocs = 0, frees = 0;
        {
            TrackHeap th;
            m.render(buf.data(), 1024);
            m.render(buf.data(), 1024);
            allocs = th.allocs();
            frees = th.frees();
        }
        const uint64_t stolen = m.stats().stolen.load();
        m.collect();
        check(allocs == 0 && frees == 0 && stolen >= 700 - 512,
              "R1b: 700 paused voices with 512 virtual voices: %llu allocs, %llu frees, %llu stolen",
              (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)stolen);
    }
    // R1c: 700 scheduled voices far in the future with default virtual_voices = 512.
    {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = true;
        Mixer m(cfg);
        std::vector<Source> srcs(700);
        for (Source& s : srcs) {
            s.clip = clip;
            m.play(s, Mixer::When::AtDsp, 10.0);
        }
        std::vector<float> buf(1024 * 2);
        uint64_t allocs = 0, frees = 0;
        {
            TrackHeap th;
            m.render(buf.data(), 1024);
            m.render(buf.data(), 1024);
            allocs = th.allocs();
            frees = th.frees();
        }
        const uint64_t stolen = m.stats().stolen.load();
        m.collect();
        check(allocs == 0 && frees == 0 && stolen >= 700 - 512,
              "R1c: 700 scheduled voices with 512 virtual voices: %llu allocs, %llu frees, %llu stolen",
              (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)stolen);
    }
    // R1d: 700 unopened voices (disk gated) with default virtual_voices = 512.
    {
        BankSpec bs;
        bs.samples = 10000;
        auto gated = std::make_shared<GatedBytes>(make_bank(bs));  // allowed = 0: stays unopened
        auto dclip = ClipAudio::deferred("gated-burst", LoadType::Streaming, 2, 44100, bs.samples,
                                         [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = false;
        Mixer m(cfg);
        std::vector<Source> srcs(700);
        for (Source& s : srcs) {
            s.clip = dclip;
            m.play(s);
        }
        std::vector<float> buf(1024 * 2);
        uint64_t allocs = 0, frees = 0;
        {
            TrackHeap th;
            m.render(buf.data(), 1024);
            m.render(buf.data(), 1024);
            allocs = th.allocs();
            frees = th.frees();
        }
        const int waiting = m.waiting();
        const uint64_t stolen = m.stats().stolen.load();
        for (Source& s : srcs) m.stop(s);
        gated->open_all = true;
        m.render(buf.data(), 1024);
        m.collect();
        check(allocs == 0 && frees == 0 && waiting <= 512 && stolen >= 700 - 512,
              "R1d: 700 unopened voices with 512 virtual voices: %llu allocs, %llu frees, waiting=%d, %llu stolen",
              (unsigned long long)allocs, (unsigned long long)frees, waiting, (unsigned long long)stolen);
    }
    // R1e: Stealing respects priority and effective audibility across paused and active voices.
    {
        Rig rig(44100, 2, 4);
        std::vector<Source> paused(2), quiet(2), incoming(2), high(2);
        for (Source& s : paused) {
            s.clip = clip;
            s.volume = 1.0f;
            rig.mixer.play(s);
            rig.mixer.pause(s);
        }
        for (Source& s : quiet) {
            s.clip = clip;
            s.volume = 0.5f;
            rig.mixer.play(s);
        }
        for (Source& s : incoming) {
            s.clip = clip;
            s.volume = 0.5f;
            rig.mixer.play(s);
        }
        rig.run(1024);
        const bool paused_stolen = !rig.mixer.is_playing(paused[0]) && !rig.mixer.is_playing(paused[1]);
        // Unpause the stolen ones: they must stay stopped.
        rig.mixer.unpause(paused[0]);
        rig.mixer.unpause(paused[1]);
        const bool paused_gone = !rig.mixer.is_playing(paused[0]) && !rig.mixer.is_playing(paused[1]);
        const bool active_kept = rig.mixer.is_playing(quiet[0]) && rig.mixer.is_playing(quiet[1]) &&
                                 rig.mixer.is_playing(incoming[0]) && rig.mixer.is_playing(incoming[1]);
        for (Source& s : high) {
            s.clip = clip;
            s.priority = 0;
            s.volume = 0.25f;
            rig.mixer.play(s);
        }
        rig.run(1024);
        const bool high_kept = rig.mixer.is_playing(high[0]) && rig.mixer.is_playing(high[1]);
        int active_left = 0;
        for (Source& s : quiet) active_left += rig.mixer.is_playing(s);
        for (Source& s : incoming) active_left += rig.mixer.is_playing(s);
        check(paused_stolen && paused_gone && active_kept && high_kept && active_left == 2,
              "R1e: active voices steal paused voices, and priority-0 voices steal priority-128 voices (left=%d)",
              active_left);
    }
}

void test_concurrent_loader_out_of_range_start() {
    // R2. Concurrent loader read completion and streamer open with out-of-range start frames.
    BankSpec spec;
    spec.samples = 5000;
    const std::vector<uint8_t> bank = make_bank(spec);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    RtRig rig(44100);
    constexpr int kClips = 32;
    std::vector<std::shared_ptr<ClipAudio>> clips;
    std::vector<Source> s1(kClips), s2(kClips);
    for (int i = 0; i < kClips; i++) {
        auto bytes = std::make_shared<LoggedBytes>(bank);
        clips.push_back(ClipAudio::deferred("race", LoadType::Streaming, 2, 44100, 0,
                                            [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; }));
        s1[size_t(i)].clip = clips.back();
        s2[size_t(i)].clip = clips.back();
        rig.mixer.set_position(s1[size_t(i)], 100000);  // clamped to 4999 in Stream::open()
        rig.mixer.set_position(s2[size_t(i)], 200000);
        rig.mixer.play(s1[size_t(i)]);
        rig.mixer.play(s2[size_t(i)]);
    }
    const bool all_open = wait_for([&] {
        for (int i = 0; i < kClips; i++)
            if (!s1[size_t(i)].stream || !s1[size_t(i)].stream->opened() || !s2[size_t(i)].stream ||
                !s2[size_t(i)].stream->opened())
                return false;
        return true;
    });
    int clamped_ok = 0;
    for (int i = 0; i < kClips; i++) {
        clamped_ok += (s1[size_t(i)].stream && s1[size_t(i)].stream->first_frame() == spec.samples - 1);
        clamped_ok += (s2[size_t(i)].stream && s2[size_t(i)].stream->first_frame() == spec.samples - 1);
    }
    rig.run(2048);
    check(all_open && clamped_ok == kClips * 2,
          "R2: %d concurrent deferred streams with clamped first_frame opened cleanly (%d/%d clamped to %d)",
          kClips * 2, clamped_ok, kClips * 2, spec.samples - 1);
}

void test_slow_file_read_in_memory_loop() {
    // R3. A slow file read (700+ ms stall) must not interrupt an in-memory CompressedInMemory Vorbis loop,
    // and render() must remain allocation-free.
    const int64_t vsamples = 44100;
    const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(vsamples, 6000);
    std::string err;
    auto vclip = ClipAudio::load("vorbis-loop", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
    const std::vector<float> vref = vclip ? decode_all(*vclip, 0) : std::vector<float>();
    BankSpec fspec;
    fspec.samples = 60000;
    std::vector<uint8_t> fbank = make_bank(fspec);
    std::fill(fbank.begin() + 0x3c + 8, fbank.end(), uint8_t(0));  // silent file stream so output is Vorbis alone
    auto fbytes = std::make_shared<HoldBytes>(fbank);
    ClipAudio::set_read_ahead(4096, 8 << 20);  // header alone: refills hit the file
    auto fclip = ClipAudio::load("slow-file", fbytes, LoadType::Streaming, &err);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    RtRig rig(44100);
    Source vs, fs;
    vs.clip = vclip;
    vs.loop = true;
    fs.clip = fclip;
    fs.loop = true;
    rig.mixer.play(vs);
    rig.mixer.play(fs);
    wait_for([&] {
        return vs.stream && vs.stream->opened() && vs.stream->available() >= 16384 &&
               fs.stream && fs.stream->opened() && fs.stream->available() >= 16384;
    });
    render_block(rig);
    wait_for([&] { return vs.stream->available() >= 16384 && fs.stream->available() >= 16384; });
    // Hold the file stream's next disk read and drain fs until streamer_ blocks on fbytes->hold.
    fbytes->waiting = false;
    fbytes->hold = true;
    for (int i = 0; i < 40 && !fbytes->waiting.load(); i++) {
        wait_for([&] { return vs.stream->available() >= 1024; });
        render_block(rig);
        if (fs.stream->wants_fill()) wait_for([&] { return fbytes->waiting.load(); });
    }
    const bool stalled = fbytes->waiting.load();
    uint64_t allocs = 0, frees = 0;
    for (int b = 0; b < 32; b++) {  // 32 * 1024 = 32,768 frames (~743 ms, >500 ms ring) while file read is blocked
        wait_for([&] { return vs.stream->available() >= 1024; });
        size_t at = rig.out.size();
        rig.out.resize(at + 1024 * 2);
        {
            TrackHeap th;
            rig.mixer.render(&rig.out[at], 1024);
            allocs += th.allocs();
            frees += th.frees();
        }
        rig.mixer.collect();
    }
    const bool still_stalled = fbytes->waiting.load();
    fbytes->hold = false;
    const int64_t s0 = rig.first_sound();
    const int64_t total = int64_t(rig.out.size() / 2);
    int64_t bad = -1;
    for (int64_t f = s0; s0 >= 0 && f < total && bad < 0; f++) {
        const int64_t vf = (f - s0) % vsamples;
        if (rig.out[size_t(2 * f)] != vref[size_t(2 * vf)] ||
            rig.out[size_t(2 * f + 1)] != vref[size_t(2 * vf + 1)])
            bad = f - s0;
    }
    check(vclip && fclip && stalled && still_stalled && s0 >= 0 && bad < 0 && allocs == 0 && frees == 0,
          "R3: CompressedInMemory Vorbis loop through 743 ms file stall: 0 underruns (%lld frames exact%s), "
          "%llu allocs, %llu frees on mixer thread",
          (long long)(total - std::max<int64_t>(0, s0)),
          bad >= 0 ? (", first wrong at " + std::to_string(bad)).c_str() : "",
          (unsigned long long)allocs, (unsigned long long)frees);
}

void test_cached_play_notification_race() {
    // R4. A cached Play must not lose its cached_pending_ notification when streamer_main scans concurrently.
    BankSpec spec;
    spec.samples = 60000;
    const std::vector<uint8_t> bank = make_bank(spec);
    std::string err;
    ClipAudio::set_read_ahead(4096, 8 << 20);  // a1/a2 refills hit the file
    auto a1_bytes = std::make_shared<HoldBytes>(bank);
    auto a2_bytes = std::make_shared<HoldBytes>(bank);
    auto a1 = ClipAudio::load("a1", a1_bytes, LoadType::Streaming, &err);
    auto a2 = ClipAudio::load("a2", a2_bytes, LoadType::Streaming, &err);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);  // cached keeps 32 KiB read-ahead
    auto cached = ClipAudio::load("cached", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.virtual_voices = 2048;
    cfg.frame_driven = false;
    Mixer m(cfg);
    Source sa1, sa2, sc;
    sa1.clip = a1;
    sa1.loop = true;
    sa2.clip = a2;
    sa2.loop = true;
    sc.clip = cached;
    m.play(sa1);
    m.play(sa2);
    m.play(sc);
    std::vector<float> buf(1024 * 2);
    wait_for([&] {
        return sa1.stream && sa1.stream->opened() && sa2.stream && sa2.stream->opened() && sc.stream &&
               sc.stream->opened();
    });
    // Add 80 idle paused sources so streams_ scans hold streams_mutex_ long enough to expose an out-of-order
    // cached_pending_.store(true) before streams_.push_back().
    std::vector<Source> idle(80);
    for (Source& s : idle) {
        s.clip = cached;
        m.play(s);
        m.pause(s);
    }
    wait_for([&] {
        for (const Source& s : idle)
            if (!s.stream || !s.stream->opened()) return false;
        return true;
    });
    for (int b = 0; b < 4; b++) {
        m.render(buf.data(), 1024);
        m.collect();
    }
    wait_for([&] { return sa1.stream->available() > 16000 && sa2.stream->available() > 16000; });
    // Run 3 trials: hold both a1 and a2, drain both (a1 emptier than a2, both >= half), seek sc
    // (open_stream without preceding collect()) while a1 is held, then release a1.
    // sc must always open via cached_pending_ before streamer touches a2's held top-up.
    int fast_opens = 0;
    constexpr int kTrials = 3;
    for (int trial = 0; trial < kTrials; trial++) {
        // Wait until both rings are nearly full so draining a1 one block more guarantees a1 sorts before a2.
        wait_for([&] { return sa1.stream->available() > 20000 && sa2.stream->available() > 20000; });
        a1_bytes->waiting = false;
        a1_bytes->hold = true;
        m.pause(sa2);
        m.render(buf.data(), 1024);
        m.unpause(sa2);
        for (int i = 0; i < 6; i++) m.render(buf.data(), 1024);
        wait_for([&] { return a1_bytes->waiting.load(); });
        // Hold a2 only once streamer_ is confirmed inside a1->fill().
        a2_bytes->waiting = false;
        a2_bytes->hold = true;
        m.set_position(sc, 0);
        a1_bytes->hold = false;
        // Because a2_bytes->hold stays true throughout this wait, sc can only open if streamer_
        // drains cached_pending_ before entering a2's held rest top-up.
        const bool sc_opened = wait_for([&] { return sc.stream && sc.stream->opened(); });
        // Confirm streamer_ actually hit a2's held top-up afterwards so the barrier wasn't vacuous.
        const bool a2_hit_barrier = wait_for([&] { return a2_bytes->waiting.load(); });
        fast_opens += (sc_opened && a2_hit_barrier);
        a2_bytes->hold = false;
        wait_for([&] { return sa1.stream->available() > 16000 && sa2.stream->available() > 16000; });
        m.collect();
    }
    check(fast_opens == kTrials,
          "R4: cached Play/seek keeps its priority notification across %d/%d trials (opened before held rest top-up)",
          fast_opens, kTrials);
}

void test_mem_worker_start_interleaving() {
    // F1a. Starting mem_worker_ while streamer_ is paused right at open_cached() before streams_mutex_.
    {
        BankSpec fspec;
        fspec.samples = 44100;
        const std::vector<uint8_t> fbank = make_bank(fspec);
        const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(44100, 6000);
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);
        auto fclip = ClipAudio::load("stream-cycle", std::make_shared<LoggedBytes>(fbank), LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto vclip = ClipAudio::load("mem-vorbis", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
        // Declare all state captured by worker hooks BEFORE RtRig so it always outlives the workers.
        std::atomic<int> streamer_opens{0}, mem_opens{0}, wrong_opener{0};
        std::mutex hook_mu;
        std::condition_variable hook_cv;
        bool streamer_at_cached_scan = false;
        bool release_streamer = false;
        bool streamer_finished_cached_scan = false;
        bool mem_at_open = false;
        bool release_mem = false;
        RtRig rig(44100);
        struct WorkerCleanup {
            Mixer& mixer;
            std::mutex& mu;
            std::condition_variable& cv;
            bool& rel_s;
            bool& rel_m;
            ~WorkerCleanup() {
                {
                    std::lock_guard<std::mutex> lock(mu);
                    rel_s = true;
                    rel_m = true;
                }
                cv.notify_all();
                mixer.stop_workers();
            }
        } cleanup{rig.mixer, hook_mu, hook_cv, release_streamer, release_mem};
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (o.clip_read) return;
            if (o.clip == fclip.get()) {
                if (o.opener == OpenTimes::Opener::Streamer) streamer_opens++;
                else wrong_opener++;
            } else if (o.clip == vclip.get()) {
                if (o.opener == OpenTimes::Opener::MemWorker) mem_opens++;
                else wrong_opener++;
            }
        });
        Source fs;
        fs.clip = fclip;
        fs.loop = true;
        constexpr int kMemStreams = 4;
        std::vector<Source> vs(kMemStreams);
        rig.mixer.play(fs);
        do {
            if (!wait_for([&] { return fs.stream && fs.stream->opened(); })) {
                check(false, "F1a: timed out waiting for streaming clip to open");
                break;
            }
            for (int b = 0; b < 4; b++) {
                wait_for([&] { return fs.stream->available() >= 1024; });
                rig.run(1024);  // streamer_ is actively cycling streaming clips, mem_worker_ not started yet
            }
            rig.mixer.set_streamer_scan_hook([&](bool cached_scan) {
                std::unique_lock<std::mutex> lock(hook_mu);
                if (cached_scan && !streamer_at_cached_scan) {
                    streamer_at_cached_scan = true;
                    hook_cv.notify_all();
                    hook_cv.wait(lock, [&] { return release_streamer; });
                } else if (!cached_scan && release_streamer && !streamer_finished_cached_scan) {
                    streamer_finished_cached_scan = true;
                    hook_cv.notify_all();
                }
            });
            rig.mixer.set_mem_worker_open_hook([&] {
                std::unique_lock<std::mutex> lock(hook_mu);
                if (!mem_at_open) {
                    mem_at_open = true;
                    hook_cv.notify_all();
                    hook_cv.wait(lock, [&] { return release_mem; });
                }
            });
            // 1. Wait deterministically for streamer_ to pause inside open_cached() right before streams_mutex_.
            bool b1 = false;
            {
                std::unique_lock<std::mutex> lock(hook_mu);
                b1 = hook_cv.wait_for(lock, std::chrono::seconds(5), [&] { return streamer_at_cached_scan; });
            }
            if (!b1) {
                check(false, "F1a: timed out waiting for streamer_ to reach open_cached() barrier");
                break;
            }
            // 2. Play in-memory Vorbis clips (calls ensure_mem_worker() and starts mem_worker_ while streamer_
            //    is held at the open_cached() scan boundary), then wait for mem_worker_ to pause before opening.
            for (int i = 0; i < kMemStreams; i++) {
                vs[size_t(i)].clip = vclip;
                vs[size_t(i)].loop = true;
                rig.mixer.play(vs[size_t(i)]);
            }
            bool b2 = false;
            {
                std::unique_lock<std::mutex> lock(hook_mu);
                b2 = hook_cv.wait_for(lock, std::chrono::seconds(5), [&] { return mem_at_open; });
            }
            if (!b2) {
                check(false, "F1a: timed out waiting for mem_worker_ to reach open barrier");
                break;
            }
            // 3. Release streamer_ while mem_worker_ is still held before opening, and wait until streamer_
            //    has completed open_cached() (reaches the main scan right after).
            {
                std::lock_guard<std::mutex> lock(hook_mu);
                release_streamer = true;
            }
            hook_cv.notify_all();
            bool b3 = false;
            {
                std::unique_lock<std::mutex> lock(hook_mu);
                b3 = hook_cv.wait_for(lock, std::chrono::seconds(5), [&] { return streamer_finished_cached_scan; });
            }
            if (!b3) {
                check(false, "F1a: timed out waiting for streamer_ to finish open_cached()");
                break;
            }
            int opened_while_mem_held = 0;
            for (const Source& s : vs)
                if (s.stream && s.stream->opened()) opened_while_mem_held++;
            // 4. Release mem_worker_ so it opens and refills its streams, then join all workers before checks/teardown.
            {
                std::lock_guard<std::mutex> lock(hook_mu);
                release_mem = true;
            }
            hook_cv.notify_all();
            if (!wait_for([&] {
                    for (const Source& s : vs)
                        if (!s.stream || !s.stream->opened()) return false;
                    return true;
                })) {
                check(false, "F1a: timed out waiting for mem_worker_ to open in-memory streams");
                break;
            }
            for (int b = 0; b < 24; b++) {
                wait_for([&] {
                    if (fs.stream->available() < 1024) return false;
                    for (const Source& s : vs)
                        if (s.stream->available() < 1024) return false;
                    return true;
                });
                rig.run(1024);
            }
            rig.mixer.stop_workers();  // join workers while hook_mu, hook_cv, and counters are still alive
            int dual_worker = 0, wrong_worker = 0;
            for (const Source& s : vs) {
                const uint8_t m = s.stream ? s.stream->worker_mask() : 0;
                if (m == 3) dual_worker++;
                if (m != 2) wrong_worker++;
            }
            const uint8_t fmask = fs.stream ? fs.stream->worker_mask() : 0;
            check(opened_while_mem_held == 0 && fmask == 1 && dual_worker == 0 && wrong_worker == 0 &&
                      streamer_opens == 1 && mem_opens == kMemStreams && wrong_opener == 0,
                  "F1a: barrier-forced ensure_mem_worker() while streamer paused at open_cached() and mem_worker held: "
                  "0 stolen opens (%d), 0 dual/wrong workers (%d/%d, file_mask=%u, opens=%d/%d, wrong_opener=%d)",
                  opened_while_mem_held, dual_worker, wrong_worker, unsigned(fmask), streamer_opens.load(),
                  mem_opens.load(), wrong_opener.load());
        } while (false);
    }

    // F1b. If mem_worker_ fails to start for an in-memory clip, that stream stays on streamer_ forever even
    // after a later retry starts mem_worker_ for new in-memory clips.
    {
        const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(44100, 6000);
        std::string err;
        auto vclip = ClipAudio::load("mem-retry", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
        std::atomic<int> s_opens{0}, m_opens{0};
        RtRig rig(44100);
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (o.clip_read) return;
            if (o.opener == OpenTimes::Opener::Streamer) s_opens++;
            else if (o.opener == OpenTimes::Opener::MemWorker) m_opens++;
        });
        rig.mixer.set_fail_mem_worker_starts(1);
        Source s1, s2;
        s1.clip = vclip;
        s1.loop = true;
        rig.mixer.play(s1);  // mem_worker_ start fails -> s1 owned by streamer_
        wait_for([&] { return s1.stream && s1.stream->opened(); });
        for (int b = 0; b < 8; b++) {
            wait_for([&] { return s1.stream->available() >= 1024; });
            rig.run(1024);
        }
        s2.clip = vclip;
        s2.loop = true;
        rig.mixer.play(s2);  // retry succeeds -> mem_worker_ starts, owns s2 only
        wait_for([&] { return s2.stream && s2.stream->opened(); });
        for (int b = 0; b < 24; b++) {
            wait_for([&] { return s1.stream->available() >= 1024 && s2.stream->available() >= 1024; });
            rig.run(1024);
        }
        rig.mixer.stop_workers();
        const uint8_t m1 = s1.stream ? s1.stream->worker_mask() : 0;
        const uint8_t m2 = s2.stream ? s2.stream->worker_mask() : 0;
        check(m1 == 1 && m2 == 2 && s_opens == 1 && m_opens == 1 && rig.mixer.stats().underruns.load() == 0,
              "F1b: failed mem_worker_ start keeps s1 on streamer_ (mask=%u, s_opens=%d) after retry puts s2 on "
              "mem_worker_ (mask=%u, m_opens=%d), %llu underruns",
              unsigned(m1), s_opens.load(), unsigned(m2), m_opens.load(),
              (unsigned long long)rig.mixer.stats().underruns.load());
    }

    // F1c. Deferred CompressedInMemory Vorbis clip (loaded asynchronously by loader_main) is owned solely by
    // mem_worker_ from creation through opening and refills.
    {
        const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(44100, 6000);
        auto bytes = std::make_shared<LoggedBytes>(vbank);
        auto vclip = ClipAudio::deferred("deferred-mem-vorbis", LoadType::CompressedInMemory, 2, 44100, 44100,
                                         [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; },
                                         Codec::Vorbis);
        std::atomic<int> mem_opens{0}, other_opens{0};
        RtRig rig(44100);
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (o.clip_read) return;
            if (o.opener == OpenTimes::Opener::MemWorker) mem_opens++;
            else other_opens++;
        });
        Source s;
        s.clip = vclip;
        s.loop = true;
        rig.mixer.play(s);
        wait_for([&] { return s.stream && s.stream->opened(); });
        for (int b = 0; b < 16; b++) {
            wait_for([&] { return s.stream->available() >= 1024; });
            rig.run(1024);
        }
        rig.mixer.stop_workers();
        const uint8_t m = s.stream ? s.stream->worker_mask() : 0;
        check(vclip->ready() && vclip->in_memory() && m == 2 && mem_opens == 1 && other_opens == 0,
              "F1c: deferred CompressedInMemory Vorbis owned solely by mem_worker_ (mask=%u, mem_opens=%d, other=%d)",
              unsigned(m), mem_opens.load(), other_opens.load());
    }
}

void test_orphaned_set_stream_released() {
    // F4. An orphaned Stream from Command::SetStream (when no live voice matches in apply()) must be marked
    // released so workers never open or fill it.
    BankSpec spec;
    spec.samples = 10000;
    auto gated = std::make_shared<GatedBytes>(make_bank(spec));
    auto dclip = ClipAudio::deferred("orphan-seek", LoadType::Streaming, 2, 44100, spec.samples,
                                     [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; },
                                     Codec::PCM16);
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.real_voices = 1;
    cfg.virtual_voices = 1;
    cfg.frame_driven = false;
    Mixer m(cfg);
    Source low, high;
    low.clip = dclip;
    low.priority = 200;
    high.clip = dclip;
    high.priority = 0;
    // Queue Play(low), Play(high) (which will steal low on apply()), then SetStream(low) in the same batch.
    m.play(low);
    m.play(high);
    m.set_position(low, 500);
    std::shared_ptr<Stream> orphan = low.stream;
    std::vector<float> buf(1024 * 2);
    m.render(buf.data(), 1024);
    const bool marked_released = orphan && orphan->released.load();
    gated->open_all = true;
    wait_for([&] { return high.stream && high.stream->opened(); });
    m.stop_workers();
    const bool never_opened = orphan && !orphan->opened();
    m.stop(high);
    m.render(buf.data(), 1024);
    m.collect();
    check(marked_released && never_opened,
          "F4: orphaned Stream from unmatched Command::SetStream is marked released (%d) and never opened (%d)",
          int(marked_released), int(never_opened));
}

void test_streaming_stall_resilience() {
    // F5a/F5b. Streaming stall resilience and fully-cached Streaming SFX opening on MemWorker.
    BankSpec long_spec;
    long_spec.samples = 44100 * 4;  // 4 s stereo PCM16 (~705 KiB)
    std::vector<int16_t> long_pcm;
    auto long_bytes = std::make_shared<HoldBytes>(make_bank(long_spec, &long_pcm));

    BankSpec short_spec;
    short_spec.samples = 6000;  // ~24 KiB: fits completely inside 32 KiB read-ahead HeadBytes
    std::vector<int16_t> short_pcm;
    auto short_bytes = std::make_shared<LoggedBytes>(make_bank(short_spec, &short_pcm));

    std::string err;
    ClipAudio::set_read_ahead(4096, 8 << 20);
    auto long_clip = ClipAudio::load("long-stream", long_bytes, LoadType::Streaming, &err);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    auto short_clip = ClipAudio::load("short-cached-stream", short_bytes, LoadType::Streaming, &err);

    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.frame_driven = false;
    cfg.stream_buffer_ms = 3000;
    Mixer m(cfg);

    Source s_long, s_short;
    s_long.clip = long_clip;
    s_long.loop = true;
    m.play(s_long);
    wait_for([&] { return s_long.stream && s_long.stream->opened() && s_long.stream->available() >= 44100 * 2 + 20000; });

    // Hold the long stream's next file refill, then consume 1.5 s (66,150 frames -> 65 blocks = 66,560 frames).
    long_bytes->waiting = false;
    long_bytes->hold = true;
    std::vector<float> out(65 * 1024 * 2);
    bool stall_entered = false;
    bool short_opened_during_stall = false;
    bool streamer_still_stalled = false;
    double short_open_ms = -1.0;
    auto read_count = [&] {
        std::lock_guard<std::mutex> lock(short_bytes->mutex);
        return int(short_bytes->reads.size());
    };
    const int short_reads_before = read_count();
    for (int b = 0; b < 65; b++) {
        m.render(&out[size_t(b) * 1024 * 2], 1024);
        // Once s_long drops below its refill threshold, wait deterministically for streamer_ to enter
        // long_bytes->read() rather than racing its 4 ms idle poll with tight render() blocks.
        if (!stall_entered && (long_bytes->waiting.load() || s_long.stream->wants_fill())) {
            stall_entered = wait_for([&] { return long_bytes->waiting.load(); });
            if (stall_entered) {
                // While streamer_ is blocked inside long_bytes->read(), play the fully-cached Streaming SFX.
                s_short.clip = short_clip;
                const double t0 = now_seconds();
                m.play(s_short);
                short_opened_during_stall = wait_for([&] { return s_short.stream && s_short.stream->opened(); });
                short_open_ms = (now_seconds() - t0) * 1000.0;
                streamer_still_stalled = long_bytes->waiting.load();
                m.stop(s_short);
            }
        }
    }
    const int short_reads_after = read_count();
    const uint64_t underruns = m.stats().underruns.load();
    long_bytes->hold = false;
    m.stop(s_long);
    std::vector<float> discard(1024 * 2);
    m.render(discard.data(), 1024);
    m.collect();

    // Check every rendered frame of the long stream was bit-exact during the 1.5 s stall (skipping any
    // block where s_short overlapped if it ever sounded; s_short was stopped before the next render()).
    bool exact = true;
    for (int64_t f = 0; f < 65 * 1024; f++) {
        if (out[size_t(2 * f)] != s16(long_pcm[size_t(2 * f)]) ||
            out[size_t(2 * f + 1)] != s16(long_pcm[size_t(2 * f + 1)])) {
            exact = false;
            break;
        }
    }
    check(short_clip && short_clip->fully_cached() && short_clip->mixer_decodable() && !long_clip->fully_cached() &&
              stall_entered && underruns == 0 && exact,
          "F5a: 3 s stream buffer rides through 1.5 s disk stall (stall=%d, underruns=%llu, exact=%d)",
          int(stall_entered), (unsigned long long)underruns, int(exact));
    check(short_opened_during_stall && streamer_still_stalled && short_reads_after == short_reads_before,
          "F5b: fully-cached Streaming SFX opens on MemWorker while streamer is stalled (opened=%d in %.1f ms, stalled=%d, extra reads=%d)",
          int(short_opened_during_stall), short_open_ms, int(streamer_still_stalled),
          short_reads_after - short_reads_before);
}

}  // namespace

// The decode-once cache (ClipAudio::decode_once) under a fight's load: in real time, many voices of a few short
// Vorbis clips start, end and are cut off, so the loader decodes clips once while the in-memory worker opens and
// fills voices of the same clips; clips are dropped and loaded again (as a game's FMOD shim does). Nothing may crash,
// fail or run dry for good, and every clip's later voices read its decoded samples.
void test_decode_once_stress() {
    const int64_t want = 22050;  // 0.5 s
    int64_t samples = 0;
    const std::vector<uint8_t> bank = make_vorbis_bank(want, want / 4, &samples);
    ClipAudio::set_decode_cache(8u << 20, 3.0);
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.block = 512;
    cfg.frame_driven = false;
    cfg.memory_buffer_ms = 250;
    Mixer m(cfg);
    constexpr int kClips = 6, kSources = 24;
    std::vector<std::shared_ptr<ClipAudio>> clips(kClips);
    auto load = [&](int i) {
        std::string err;
        clips[size_t(i)] = ClipAudio::load("stress#" + std::to_string(i), std::make_shared<MemoryBytes>(bank),
                                           LoadType::CompressedInMemory, &err);
    };
    for (int i = 0; i < kClips; i++) load(i);
    std::vector<Source> sources(kSources);
    std::vector<float> out(size_t(cfg.block) * 2);
    uint32_t rnd = 12345;
    auto next = [&] { return rnd = rnd * 1664525u + 1013904223u, rnd >> 8; };
    const char* soak_env = std::getenv("RADICAL_AUDIO_SOAK");
    const bool soak = soak_env && *soak_env && std::strcmp(soak_env, "0") != 0;
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    constexpr int kDeterministicIters = 240;
    int plays = 0;
    for (int iter = 0; soak ? (std::chrono::steady_clock::now() < t_end) : (iter < kDeterministicIters); iter++) {
        for (int k = 0; k < 3; k++) {
            Source& s = sources[next() % kSources];
            s.clip = clips[next() % kClips];
            s.start_frame = 0;
            m.play(s);
            plays++;
        }
        if (next() % 4 == 0) m.stop(sources[next() % kSources]);
        if (next() % 16 == 0) load(int(next() % kClips));  // the old clip lives on in the voices that play it
        m.render(out.data(), cfg.block);
        m.collect();
        if (soak)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        else
            std::this_thread::yield();
    }
    // Wait for any in-flight decode_once jobs to settle before verifying cached playback.
    wait_for([&] {
        for (const auto& c : clips)
            if (c && c->decode_claimed() && !c->decoded()) return false;
        return true;
    });
    for (Source& s : sources) m.stop(s);
    m.render(out.data(), cfg.block);
    m.collect();
    // A later voice of a clip decoded once reads its samples: its stream is one the mixer fills (not a decoder's).
    int read_cached = 0, decoded = 0;
    for (int i = 0; i < kClips; i++) {
        if (!clips[size_t(i)]->decoded()) continue;
        decoded++;
        Source s;
        s.clip = clips[size_t(i)];
        m.play(s);
        wait_for([&] { return s.stream && s.stream->settled(); });
        if (s.stream && s.stream->opened() && !s.stream->streamer_filled()) read_cached++;
        m.stop(s);
        m.render(out.data(), cfg.block);
        m.collect();
    }
    const ClipAudio::DecodeCacheFigures f = ClipAudio::decode_cache_figures();
    check(f.clips > 0 && f.failed == 0 && decoded > 0 && read_cached == decoded,
          "decode-once stress: %d plays, %u clips decoded once, %u failed; %d of the %d decoded clips' next voices read "
          "the samples", plays, f.clips, f.failed, read_cached, decoded);
    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    ClipAudio::set_decode_cache(0, 3.0);
}

void test_decode_once_tight_budget_and_shutdown() {
    // 1. Tight-budget concurrent stress: budget holds only ~2 of 6 clips so eviction + re-decode fire repeatedly
    //    under concurrency, and g_decoded_clips must never accumulate duplicate entries.
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        const int64_t want = 22050;  // 0.5 s stereo -> ~88 KiB decoded
        int64_t samples = 0;
        const std::vector<uint8_t> bank = make_vorbis_bank(want, want / 4, &samples);
        const uint64_t clip_bytes = uint64_t(samples) * 2 * sizeof(int16_t);
        const uint64_t base_used = ClipAudio::decode_cache_figures().used_bytes;
        const uint32_t evicted_before = ClipAudio::decode_cache_figures().evicted;
        ClipAudio::set_decode_cache(clip_bytes * 2 + 1024, 3.0);
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.block = 512;
        cfg.frame_driven = false;
        cfg.memory_buffer_ms = 250;
        constexpr int kClips = 6, kSources = 12;
        std::vector<std::shared_ptr<ClipAudio>> clips(kClips);
        for (int i = 0; i < kClips; i++) {
            std::string err;
            clips[size_t(i)] = ClipAudio::load("tight#" + std::to_string(i), std::make_shared<MemoryBytes>(bank),
                                               LoadType::CompressedInMemory, &err);
        }
        size_t max_list_size = 0;
        {
            Mixer m(cfg);
            std::vector<Source> sources(kSources);
            std::vector<float> out(size_t(cfg.block) * 2);
            uint32_t rnd = 67890;
            auto next = [&] { return rnd = rnd * 1664525u + 1013904223u, rnd >> 8; };
            for (int round = 0; round < 4; round++) {
                // Play a rotating pair of clips repeatedly so decode_once fills the 2-clip cache under concurrency.
                for (int step = 0; step < 8; step++) {
                    for (int k = 0; k < 2; k++) {
                        Source& s = sources[next() % kSources];
                        s.clip = clips[(round * 2 + (step + k) % 3) % kClips];
                        s.start_frame = 0;
                        m.play(s);
                    }
                    max_list_size = std::max(max_list_size, ClipAudio::decoded_list_size_for_tests());
                    m.render(out.data(), cfg.block);
                    m.collect();
                }
                // Wait for worker decode_once to finish at least one clip and register it in g_decoded_clips,
                // then evict so eviction + re-decode reliably interleave under concurrency.
                wait_for([&] { return ClipAudio::decoded_list_size_for_tests() >= 1; });
                max_list_size = std::max(max_list_size, ClipAudio::decoded_list_size_for_tests());
                ClipAudio::evict_decoded(int64_t(clip_bytes * 2), 0.0);
                m.render(out.data(), cfg.block);
                m.collect();
            }
            for (Source& s : sources) m.stop(s);
            m.render(out.data(), cfg.block);
            m.collect();
            m.stop_workers();
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        const ClipAudio::DecodeCacheFigures f = ClipAudio::decode_cache_figures();
        check(f.evicted > evicted_before && f.failed == 0 && max_list_size <= size_t(kClips),
              "tight-budget stress: eviction fired (%u total), 0 failed (%u), max registry size %llu (<= %d)",
              f.evicted - evicted_before, f.failed, (unsigned long long)max_list_size, kClips);
        clips.clear();
        check(ClipAudio::decode_cache_figures().used_bytes == base_used,
              "tight-budget stress: all decoded bytes reclaimed after shutdown (%llu vs %llu)",
              (unsigned long long)ClipAudio::decode_cache_figures().used_bytes, (unsigned long long)base_used);
        ClipAudio::set_decode_cache(0, 3.0);
    }

    // 2. Mixer shutdown with queued and in-flight decode jobs releases decode_claimed_ and refunds budget,
    //    so a subsequent Mixer can decode the clips cleanly.
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        const int64_t want = 22050;  // 0.5 s -> ~11 pieces of 2048 frames (already memoized)
        int64_t samples = 0;
        const std::vector<uint8_t> bank = make_vorbis_bank(want, want / 4, &samples);
        const uint64_t clip_bytes = uint64_t(samples) * 2 * sizeof(int16_t);
        const uint64_t base_used = ClipAudio::decode_cache_figures().used_bytes;
        ClipAudio::set_decode_cache(16u << 20, 3.0);
        constexpr int kClips = 6;
        std::vector<std::shared_ptr<ClipAudio>> clips(kClips);
        for (int i = 0; i < kClips; i++) {
            std::string err;
            clips[size_t(i)] = ClipAudio::load("shut#" + std::to_string(i), std::make_shared<MemoryBytes>(bank),
                                               LoadType::CompressedInMemory, &err);
            clips[size_t(i)]->count_play();  // ready to decode on next Play
        }
        {
            MixerConfig cfg;
            cfg.rate = 44100;
            cfg.block = 512;
            cfg.frame_driven = false;
            Mixer m1(cfg);
            std::vector<Source> srcs(kClips);
            for (int i = 0; i < kClips; i++) {
                srcs[size_t(i)].clip = clips[size_t(i)];
                m1.play(srcs[size_t(i)]);
            }
            // Shut down immediately while decode jobs are in-flight and queued in decode_queue_.
            m1.stop_workers();
        }
        int decoded_before = 0, wedged = 0;
        for (const auto& c : clips) {
            if (c->decoded()) decoded_before++;
            else if (c->decode_claimed()) wedged++;
        }
        const uint64_t used_after_m1 = ClipAudio::decode_cache_figures().used_bytes;
        check(wedged == 0 && used_after_m1 == base_used + uint64_t(decoded_before) * clip_bytes,
              "shutdown with queued/in-flight decodes: 0 wedged claims (%d), %d finished, used=%llu matches",
              wedged, decoded_before, (unsigned long long)used_after_m1);
        // A second Mixer can now decode all remaining clips.
        {
            MixerConfig cfg;
            cfg.rate = 44100;
            cfg.block = 512;
            cfg.frame_driven = false;
            Mixer m2(cfg);
            std::vector<Source> srcs(kClips);
            for (int i = 0; i < kClips; i++) {
                srcs[size_t(i)].clip = clips[size_t(i)];
                m2.play(srcs[size_t(i)]);
            }
            const bool all_done = wait_for([&] {
                for (const auto& c : clips)
                    if (!c->decoded()) return false;
                return true;
            });
            check(all_done, "subsequent Mixer decodes all clips after prior shutdown");
            m2.stop_workers();
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(0, 3.0);
    }

    // 3. memory_buffer_ms=250 produces a ~250 ms ring (not 500 ms), and Stream::open sizes from actual mixer_dec.
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(0, 3.0);
        const int64_t want = 88200;  // 2.0 s at 44100 Hz
        int64_t samples = 0;
        const std::vector<uint8_t> bank = make_vorbis_bank(want, want / 4, &samples);
        std::string err;
        auto clip = ClipAudio::load("ring-250ms", std::make_shared<MemoryBytes>(bank), LoadType::CompressedInMemory, &err);
        check(clip != nullptr, "250 ms ring: clip loads");
        if (clip) {
            MixerConfig cfg;
            cfg.rate = 44100;
            cfg.block = 512;
            cfg.frame_driven = false;
            cfg.stream_buffer_ms = 3000;
            cfg.memory_buffer_ms = 250;
            Mixer m(cfg);
            Source s;
            s.clip = clip;
            m.play(s);
            const bool opened = wait_for([&] { return s.stream && s.stream->opened(); });
            const size_t cap = s.stream ? s.stream->capacity() : 0;
            check(opened && cap == 44100 / 4,
                  "memory_buffer_ms=250 produces 250 ms ring (%llu frames, expected %d, not 500 ms)",
                  (unsigned long long)cap, 44100 / 4);
            m.stop(s);
            m.stop_workers();

            // Stream::open picks capacity from actual mixer_dec returned by clip->open():
            // Vorbis (not decoded) -> stream capacity 22050, NOT mixer capacity 4096.
            Stream st_vorbis(clip, 0, false);
            check(st_vorbis.open(22050, 4096, nullptr, true, 4096) == Stream::Opening::Opened &&
                      st_vorbis.capacity() == 22050 && st_vorbis.streamer_filled(),
                  "Stream::open: Vorbis snapshot gets stream ring (22050), not mixer ring (4096)");

            // After decode-once -> mixer capacity 4096 and !streamer_filled.
            ClipAudio::set_decode_cache(4 * 1024 * 1024, 3.0);
            check(clip->decode_once() && clip->decoded(), "Stream::open: clip decoded once");
            Stream st_pcm(clip, 0, false);
            check(st_pcm.open(22050, 4096, nullptr, true, 4096) == Stream::Opening::Opened &&
                      st_pcm.capacity() == 4096 && !st_pcm.streamer_filled(),
                  "Stream::open: decoded-once snapshot gets mixer ring (4096)");

            // After eviction -> back to stream capacity 22050.
            ClipAudio::evict_decoded(INT64_MAX, 0.0);
            Stream st_after(clip, 0, false);
            check(st_after.open(22050, 4096, nullptr, true, 4096) == Stream::Opening::Opened &&
                      st_after.capacity() == 22050 && st_after.streamer_filled(),
                  "Stream::open: evicted snapshot reverts to stream ring (22050)");
            ClipAudio::set_decode_cache(0, 3.0);
        }
    }
}

// A real-time Mixer stream of one-shot and cold 2-shot clips must not evict hot repeated clips in a tight budget.
void test_decode_once_hot_vs_cold_stream() {
    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    const int64_t want = 22050;  // 0.5 s stereo -> ~88 KiB decoded
    int64_t samples = 0;
    const std::vector<uint8_t> bank = make_vorbis_bank(want, want / 4, &samples);
    const uint64_t clip_bytes = uint64_t(samples) * 2 * sizeof(int16_t);
    const uint64_t base_used = ClipAudio::decode_cache_figures().used_bytes;
    ClipAudio::set_decode_cache(clip_bytes * 2 + 1024, 3.0);  // fits exactly 2 clips

    auto load = [&](const std::string& name) {
        std::string err;
        return ClipAudio::load(name, std::make_shared<MemoryBytes>(bank), LoadType::CompressedInMemory, &err);
    };
    auto hot0 = load("hot#0");
    auto hot1 = load("hot#1");
    check(hot0 && hot1, "hot-vs-cold: hot clips load");
    if (!hot0 || !hot1) {
        ClipAudio::set_decode_cache(0, 3.0);
        return;
    }

    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.block = 512;
    cfg.frame_driven = false;
    cfg.memory_buffer_ms = 250;
    {
        Mixer m(cfg);
        Source s0, s1, oneshot_src;
        s0.clip = hot0;
        s1.clip = hot1;
        std::vector<float> out(size_t(cfg.block) * 2);

        // Warm up hot0 and hot1 so both decode once and build strong heat.
        for (int i = 0; i < 8; i++) {
            m.play(s0);
            m.play(s1);
            m.render(out.data(), cfg.block);
            m.collect();
        }
        const bool hot_decoded = wait_for([&] { return hot0->decoded() && hot1->decoded(); });
        check(hot_decoded, "hot-vs-cold: both hot clips decoded once");

        // Age hot clips past kEvictIdleSeconds so pure LRU would immediately evict them.
        hot0->age_play_for_tests(ClipAudio::kEvictIdleSeconds + 1.0);
        hot1->age_play_for_tests(ClipAudio::kEvictIdleSeconds + 1.0);
        const uint32_t ev_before = ClipAudio::decode_cache_figures().evicted;

        // Play 10 one-shot clips (1 play each) and 6 cold 2-shot clips (2 plays each).
        std::vector<std::shared_ptr<ClipAudio>> cold_clips;
        for (int i = 0; i < 10; i++) {
            auto c = load("oneshot#" + std::to_string(i));
            cold_clips.push_back(c);
            m.play_one_shot(oneshot_src, c, 1.0f);
        }
        for (int i = 0; i < 6; i++) {
            auto c = load("cold2#" + std::to_string(i));
            cold_clips.push_back(c);
            m.play_one_shot(oneshot_src, c, 1.0f);
            m.play_one_shot(oneshot_src, c, 1.0f);
        }
        // Let loader process the entire decode queue.
        for (int i = 0; i < 20; i++) {
            m.render(out.data(), cfg.block);
            m.collect();
            std::this_thread::yield();
        }
        const bool claims_settled = wait_for([&] {
            for (const auto& c : cold_clips)
                if (c && c->decode_claimed()) return false;
            return true;
        });
        check(claims_settled, "hot-vs-cold: cold decode claims settled");

        const auto figs = ClipAudio::decode_cache_figures();
        check(hot0->decoded() && hot1->decoded() && figs.evicted == ev_before && figs.failed == 0,
              "hot-vs-cold: hot clips stay cached with 0 evictions (%u) and 0 failures (%u)",
              figs.evicted - ev_before, figs.failed);

        // Next play of hot0 still opens directly as mixer-decodable PCM.
        m.play(s0);
        wait_for([&] { return s0.stream && s0.stream->settled(); });
        check(s0.stream && s0.stream->opened() && !s0.stream->streamer_filled(),
              "hot-vs-cold: subsequent play of hot clip reads cached PCM on mixer thread");
        m.stop(s0);
        m.stop(s1);
        m.stop(oneshot_src, true);
        m.render(out.data(), cfg.block);
        m.collect();
        m.stop_workers();
    }
    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    hot0.reset();
    hot1.reset();
    check(ClipAudio::decode_cache_figures().used_bytes == base_used, "hot-vs-cold: all decoded bytes reclaimed");
    ClipAudio::set_decode_cache(0, 3.0);
}

void test_virtual_compressed_voice_storm() {
    // Virtual CompressedInMemory Vorbis voices must not drain their ring buffers, wake workers for
    // silent decoding, or trigger underruns; they advance their cursor in O(1), finish naturally when
    // non-looping, and resume cleanly if promoted back to real.
    const int64_t samples = 22050;  // 0.5 s at 44.1 kHz
    const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(samples, 2000);
    std::string err;
    auto clip = ClipAudio::load("vorbis-storm", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
    check(bool(clip), "virtual storm: loaded Vorbis clip");
    if (!clip) return;

    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.block = 1024;
    cfg.real_voices = 4;
    cfg.virtual_voices = 64;
    cfg.frame_driven = false;
    Mixer m(cfg);

    std::vector<Source> real_src(4);
    for (auto& s : real_src) {
        s.clip = clip;
        s.priority = 0;
        s.loop = true;
        m.play(s);
    }
    std::vector<Source> virt_oneshot(12);
    for (auto& s : virt_oneshot) {
        s.clip = clip;
        s.priority = 128;
        s.loop = false;
        m.play(s);
    }
    Source virt_loop;
    virt_loop.clip = clip;
    virt_loop.priority = 128;
    virt_loop.loop = true;
    m.play(virt_loop);

    const bool all_opened = wait_for([&] {
        for (const auto& s : real_src)
            if (!s.stream || !s.stream->opened()) return false;
        for (const auto& s : virt_oneshot)
            if (!s.stream || !s.stream->opened()) return false;
        return virt_loop.stream && virt_loop.stream->opened();
    });
    check(all_opened, "virtual storm: all 17 Vorbis streams opened");

    std::vector<float> out(size_t(cfg.block) * 2);
    // Render 2 blocks so virtual_paused latches and rings settle.
    for (int b = 0; b < 2; ++b) {
        wait_for([&] {
            for (const auto& s : real_src)
                if (s.stream->available() < size_t(cfg.block)) return false;
            return true;
        });
        m.render(out.data(), cfg.block);
        m.collect();
    }
    bool all_virtual_paused = virt_loop.stream->virtual_paused.load();
    for (const auto& s : virt_oneshot) all_virtual_paused &= s.stream->virtual_paused.load();
    bool no_real_paused = true;
    for (const auto& s : real_src) no_real_paused &= !s.stream->virtual_paused.load();
    check(all_virtual_paused && no_real_paused,
          "virtual storm: excess voices set virtual_paused while real voices stay active");

    // Snapshot ring availability of virtual looping voice; advancing 24 blocks (~0.55 s) must not drain it.
    const size_t virt_avail_before = virt_loop.stream->available();
    for (int b = 0; b < 24; ++b) {
        wait_for([&] {
            for (const auto& s : real_src)
                if (s.stream->available() < size_t(cfg.block)) return false;
            return true;
        });
        m.render(out.data(), cfg.block);
        m.collect();
    }
    const size_t virt_avail_after = virt_loop.stream->available();
    bool oneshots_finished = true;
    for (const auto& s : virt_oneshot) oneshots_finished &= !m.is_playing(s);
    check(oneshots_finished && m.is_playing(virt_loop),
          "virtual storm: non-looping virtual voices finish on schedule while looping virtual voice stays alive");
    check(virt_avail_after >= virt_avail_before,
          "virtual storm: virtual voice did not drain its ring buffer (before=%llu after=%llu)",
          (unsigned long long)virt_avail_before, (unsigned long long)virt_avail_after);

    // Stop the 4 real voices; the looping virtual voice promotes to real and produces audible output.
    for (auto& s : real_src) m.stop(s);
    float peak = 0.0f;
    for (int b = 0; b < 8; ++b) {
        wait_for([&] { return virt_loop.stream->available() >= size_t(cfg.block); });
        m.render(out.data(), cfg.block);
        m.collect();
        for (float v : out) peak = std::max(peak, std::fabs(v));
    }
    check(!virt_loop.stream->virtual_paused.load() && peak > 0.05f && m.stats().underruns.load() == 0,
          "virtual storm: promoted voice un-pauses and sounds with 0 underruns (peak=%.3f underruns=%llu)",
          double(peak), (unsigned long long)m.stats().underruns.load());
    m.stop(virt_loop);
    m.render(out.data(), cfg.block);
    m.collect();
    m.stop_workers();
}

// --- Cutscene / streaming pre-warm, setup caching, fair open priority & late-open catch-up -------

static std::vector<uint8_t> make_vorbis_bank_custom(int channels, int rate, float quality, int64_t samples,
                                                    uint32_t& crc_out, int64_t* samples_out = nullptr) {
    vorbis_info vi{};
    vorbis_info_init(&vi);
    if (vorbis_encode_init_vbr(&vi, channels, rate, quality) != 0) {
        vorbis_info_clear(&vi);
        return {};
    }
    vorbis_dsp_state vd{};
    vorbis_block vb{};
    vorbis_comment vc{};
    vorbis_comment_init(&vc);
    vorbis_analysis_init(&vd, &vi);
    vorbis_block_init(&vd, &vb);
    ogg_packet id{}, comm{}, setup{};
    vorbis_analysis_headerout(&vd, &vc, &id, &comm, &setup);
    crc_out = crc32(setup.packet, size_t(setup.bytes));

    std::vector<uint8_t> packets;
    auto drain = [&] {
        while (vorbis_analysis_blockout(&vd, &vb) == 1) {
            vorbis_analysis(&vb, nullptr);
            vorbis_bitrate_addblock(&vb);
            ogg_packet op{};
            while (vorbis_bitrate_flushpacket(&vd, &op)) {
                const uint16_t sz = uint16_t(op.bytes);
                packets.push_back(uint8_t(sz & 0xff));
                packets.push_back(uint8_t(sz >> 8));
                packets.insert(packets.end(), op.packet, op.packet + op.bytes);
            }
        }
    };
    int64_t written = 0;
    while (written < samples) {
        const int chunk = int(std::min<int64_t>(1024, samples - written));
        float** buf = vorbis_analysis_buffer(&vd, chunk);
        for (int i = 0; i < chunk; i++) {
            const float v = 0.4f * std::sin(2.0 * kPi * 440.0 * double(written + i) / double(rate));
            for (int c = 0; c < channels; c++) buf[c][i] = v;
        }
        vorbis_analysis_wrote(&vd, chunk);
        drain();
        written += chunk;
    }
    vorbis_analysis_wrote(&vd, 0);
    drain();
    packets.push_back(0);
    packets.push_back(0);
    vorbis_block_clear(&vb);
    vorbis_dsp_clear(&vd);
    vorbis_comment_clear(&vc);
    vorbis_info_clear(&vi);

    if (samples_out) *samples_out = samples;
    auto put32 = [](std::vector<uint8_t>& b, uint32_t v) {
        for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
    };
    auto put64 = [](std::vector<uint8_t>& b, uint64_t v) {
        for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
    };
    // Rate table index in FSB5: 44100=8, 48000=9, 32000=7, 24000=6, 22050=5
    int rate_idx = 8;
    if (rate == 48000) rate_idx = 9;
    else if (rate == 32000) rate_idx = 7;
    else if (rate == 24000) rate_idx = 6;
    else if (rate == 22050) rate_idx = 5;
    const uint64_t ch_idx = channels == 1 ? 0u : 1u;

    std::vector<uint8_t> sh;
    // has_chunks=1 (bit 0)
    const uint64_t packed = 1ull | (uint64_t(rate_idx) << 1) | (ch_idx << 5) | (uint64_t(samples) << 34);
    put64(sh, packed);
    // Vorbis chunk (type 11): size=4 (CRC only, no seek table), last chunk (bit 0 = 0)
    put32(sh, (11u << 25) | (4u << 1));
    put32(sh, crc_out);
    while (sh.size() % 32 != 0) sh.push_back(0);

    std::vector<uint8_t> bank;
    bank.insert(bank.end(), {'F', 'S', 'B', '5'});
    put32(bank, 1);  // version
    put32(bank, 1);  // num_samples
    put32(bank, uint32_t(sh.size()));
    put32(bank, 0);  // name_table_size
    put32(bank, uint32_t(packets.size()));
    put32(bank, uint32_t(Codec::Vorbis));
    bank.resize(0x3c, 0);
    bank.insert(bank.end(), sh.begin(), sh.end());
    bank.insert(bank.end(), packets.begin(), packets.end());
    return bank;
}

void test_streamer_promotion_reserve() {
    // A late 48 kHz reseek can consume an entire 2048-frame chunk just catching up
    // to a 24 kHz mixer. The next 2048 frames then leave the interpolator two short
    // at the end of the second block, and the third block loses all its input.
    struct SeekBytes : GatedBytes {
        explicit SeekBytes(std::vector<uint8_t> bytes) : GatedBytes(std::move(bytes)) { open_all = true; }
        std::atomic<bool> armed{false};
        TestGate seek;
        bool read(uint64_t off, void* dst, size_t len) override {
            if (armed.exchange(false)) seek.arrive_and_wait();
            return GatedBytes::read(off, dst, len);
        }
    };
    constexpr int block = 512, input = block * 2, virtual_blocks = 599;
    constexpr int target = (virtual_blocks + 1) * input;
    uint32_t crc = 0;
    auto file = std::make_shared<SeekBytes>(make_vorbis_bank_custom(2, 48000, 0.4f, 16 * 48000, crc));
    std::string err;
    Source s, other;
    ClipAudio::set_read_ahead(4096, 8 << 20);
    s.clip = ClipAudio::load("promoted", file, LoadType::Streaming, &err);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    check(bool(s.clip), "reserve: synthetic streaming Vorbis loaded (%s)", err.c_str());
    if (!s.clip) return;
    other.clip = s.clip;
    MixerConfig cfg;
    cfg.block = block;
    cfg.rate = 24000;
    cfg.stream_buffer_ms = 1500;
    cfg.trace_underruns = true;
    Mixer m(cfg);
    s.volume = other.volume = 0;
    m.play(s);
    m.play(other);
    const bool ready = wait_for([&] {
        return s.stream && other.stream && s.stream->opened() && other.stream->opened() &&
               s.stream->prefill_skipped() && other.stream->prefill_skipped();
    });
    check(ready, "reserve: two silent streams started without prefill");
    if (!ready) return;
    float out[2 * block];
    for (int i = 0; i < virtual_blocks; ++i) m.render(out, block);
    auto hold = std::make_shared<TestGate>();
    // Simulate a worker occupied with other I/O after the first ordinary refill.
    // Keep the worker parked for three render calls, independent of machine speed.
    m.set_streamer_scan_hook([stream = s.stream, hold](bool cached) {
        if (!cached && stream->available() >= 4096) hold->arrive_and_wait();
    });
    file->armed = true;
    s.volume = 0.09f;
    m.update_params(s);
    m.render(out, block);
    m.collect();
    check(file->seek.wait_hit(), "reserve: first seek started at deep virtual cursor");
    other.volume = 0.05f;
    m.update_params(other);
    m.render(out, block);
    m.render(out, block);
    m.collect();
    check(s.stream->needs_reseek() && other.stream->needs_reseek(), "reserve: two elapsed blocks and competing reseek");
    file->seek.release();
    const bool parked = hold->wait_hit();
    const size_t reserve = s.stream->available();
    check(parked && s.stream->first_frame() == target && reserve >= 6144,
          "reserve: catch-up and three blocks ready (first=%lld buffered=%llu)",
          (long long)s.stream->first_frame(), (unsigned long long)reserve);
    float peaks[3] = {};
    for (int i = 0; i < 3; ++i) {
        s.volume -= 0.005f;
        m.update_params(s);
        m.render(out, block);
        for (float sample : out) peaks[i] = std::max(peaks[i], std::fabs(sample));
    }
    const auto& misses = m.underrun_records();
    check(peaks[0] > 0.01f && peaks[1] > 0.01f && peaks[2] > 0.01f &&
              m.position(s) == target + 5 * input && misses.empty() && m.stats().underruns.load() == 0,
          "reserve: resumed on time through third block (peaks=%.4f/%.4f/%.4f cursor=%lld deficits=%lld/%lld)",
          double(peaks[0]), double(peaks[1]), double(peaks[2]), (long long)m.position(s),
          misses.empty() ? 0LL : (long long)misses[0].missing_delta,
          misses.size() < 2 ? 0LL : (long long)misses[1].missing_delta);
    // Replace the pending competitor while the worker is blocked. An explicit
    // seek must cancel its stale promotion and keep the paused cursor intact.
    m.stop(s);
    m.pause(other);
    const int64_t tail = other.clip->length() - 3 * input / 2;
    m.set_position(other, tail);
    m.render(out, block);
    hold->release();
    m.set_streamer_scan_hook(nullptr);
    check(wait_for([&] { return other.stream->opened() && other.stream->producer_done(); }),
          "reserve: explicit seek opens a short tail without waiting for the full reserve");
    m.render(out, block);
    check(m.position(other) == tail, "reserve: paused seek stays at requested sample");
    m.unpause(other);
    m.render(out, block);
    check(m.position(other) == tail + input, "reserve: sought tail resumes on the first available block");
    m.render(out, block);
    check(!m.is_playing(other), "reserve: short tail finishes at EOF");
    m.collect();

    // The promotion itself can also have less than one normal prefill left.
    Source short_tail;
    short_tail.clip = s.clip;
    short_tail.start_frame = short_tail.clip->length() - 7 * input / 2;
    short_tail.volume = 0;
    m.play(short_tail);
    check(wait_for([&] { return short_tail.stream->opened() && short_tail.stream->prefill_skipped(); }),
          "reserve: silent start near EOF");
    m.render(out, block);
    short_tail.volume = 0.5f;
    m.update_params(short_tail);
    m.render(out, block);
    check(wait_for([&] { return short_tail.stream->opened() && short_tail.stream->producer_done(); }) &&
              short_tail.stream->available() == 3 * input / 2,
          "reserve: final partial chunk is published");
    m.render(out, block);
    check(m.position(short_tail) == short_tail.clip->length() - input / 2, "reserve: no late onset at EOF");
    m.render(out, block);
    check(!m.is_playing(short_tail), "reserve: final partial block is consumed");
    m.collect();
    m.stop_workers();

    // Protect pending opens, established critical streams, and an ordinary open
    // completed earlier in the same scan as a previously audible voice's reseek.
    enum class Rival { Queued, Critical, JustOpened };
    for (auto rival : {Rival::Queued, Rival::Critical, Rival::JustOpened}) {
        const bool just_opened = rival == Rival::JustOpened;
        Mixer worker(cfg);
        Source silent, live;
        silent.clip = live.clip = s.clip;
        silent.volume = just_opened ? 0.5f : 0.f;
        live.pitch = 0.5f;
        live.start_frame = 360 * input;
        check(!live.clip->start_cached(live.start_frame, 2048), "reserve: competing open needs file I/O");
        worker.play(silent);
        check(wait_for([&] {
            return silent.stream && silent.stream->opened() && (!just_opened || silent.stream->available() >= 16384);
        }), "reserve: priority control ready");
        worker.render(out, block);
        if (just_opened) {
            silent.volume = 0;
            worker.update_params(silent);
            for (int i = 0; i < 6; ++i) worker.render(out, block);
            check(silent.stream->virtual_paused.load() && !silent.stream->prefill_skipped(),
                  "reserve: previously audible stream virtualized");
        }
        auto before = std::make_shared<TestGate>();
        auto opened = std::make_shared<TestGate>();
        auto promoted = std::make_shared<TestGate>();
        worker.set_streamer_scan_hook([before](bool cached) {
            if (!cached) before->arrive_and_wait();
        });
        check(before->wait_hit(), "reserve: worker parked before scan");
        worker.play(live);
        worker.set_streamer_scan_hook([a = silent.stream, b = live.stream, opened, promoted](bool cached) {
            if (cached) return;
            if (a->available()) promoted->arrive_and_wait();
            else if (b->available()) opened->arrive_and_wait();
        });
        if (rival == Rival::Critical) {
            before->release();
            check(opened->wait_hit() && live.stream->available() == 2048,
                  "reserve: ordinary open publishes the usual prefill");
            worker.render(out, block);
        }
        silent.volume = 0.5f;
        worker.update_params(silent);
        worker.render(out, block);
        before->release();
        opened->release();
        const bool observed = promoted->wait_hit();
        const bool competing = rival == Rival::Queued ? !live.stream->opened() :
                               just_opened ? live.stream->available() == 2048 : live.stream->critical();
        check(observed && competing && silent.stream->available() == 2048,
              "reserve: defer optional fills for %s (promotion=%llu live=%llu)",
              just_opened ? "same-pass open" : rival == Rival::Critical ? "critical playback" : "queued open",
              (unsigned long long)silent.stream->available(), (unsigned long long)live.stream->available());
        promoted->release();
        worker.set_streamer_scan_hook(nullptr);
        check(wait_for([&] { return live.stream->available() >= 4096; }) && !worker.stats().underruns.load(),
              "reserve: competing stream serviced without underrun");
        worker.stop(silent);
        worker.stop(live);
        worker.render(out, block);
        worker.stop_workers();
    }
}

void test_vorbis_setup_prewarm() {
    std::printf("Vorbis setup header pre-warm:\n");
    // Use distinct uncommon (channels, rate, quality) setups not touched by earlier tests.
    uint32_t crc1 = 0;
    const std::vector<uint8_t> bank1 = make_vorbis_bank_custom(1, 32000, 0.37f, 16000, crc1);
    check(!bank1.empty() && crc1 != 0, "vorbis prewarm: built synthetic 1ch 32 kHz Vorbis bank");
    check(!vorbis_setup_cached(1, 32000, crc1), "vorbis prewarm: setup not cached before pre-warm");

    {
        RtRig rig(48000);
        rig.mixer.prewarm_vorbis_setup(1, 32000, crc1);
        const bool warmed = wait_for([&] { return vorbis_setup_cached(1, 32000, crc1); });
        check(warmed, "vorbis prewarm: Mixer::prewarm_vorbis_setup caches headers + shared codebook tables on loader");
        rig.mixer.stop_workers();
    }

    // Loading a deferred Vorbis clip on the loader thread also pre-warms its setup before any Play().
    uint32_t crc2 = 0;
    const std::vector<uint8_t> bank2 = make_vorbis_bank_custom(2, 24000, 0.43f, 16000, crc2);
    check(!bank2.empty() && crc2 != 0 && !vorbis_setup_cached(2, 24000, crc2),
          "vorbis prewarm: second setup (2ch 24 kHz) not cached before load");
    {
        RtRig rig(48000);
        auto bytes = std::make_shared<MemoryBytes>(bank2);
        auto clip = ClipAudio::deferred("vorbis_deferred", LoadType::Streaming, 2, 24000, 16000,
                                        [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; },
                                        Codec::Vorbis);
        rig.mixer.load_clip(clip, Mixer::LoadPriority::Background);
        const bool warmed = wait_for([&] { return clip->ready() && vorbis_setup_cached(2, 24000, crc2); });
        check(warmed, "vorbis prewarm: worker ClipAudio::read pre-warms Vorbis setup before Play()");
        rig.mixer.stop_workers();
    }
}

void test_streaming_prewarm_and_cleanup() {
    std::printf("Streaming clip pre-warm, immediate Play consumption & cleanup:\n");
    BankSpec spec;
    spec.samples = 96000;  // ~2.18 s @ 44100 Hz
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };

    // 1. Pre-warm opens compact prefill stream on worker; Play() at frame 0 consumes it immediately with
    //    ~0 ms latency, expands ring to full playback capacity, and does 0 extra opens.
    {
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto bytes = std::make_shared<HoldBytes>(bank);
        bytes->hold = true;
        auto clip = ClipAudio::deferred("stream_prewarm", LoadType::Streaming, 2, 44100, spec.samples,
                                        [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; },
                                        Codec::PCM16);
        RtRig rig(44100);
        std::atomic<int> stream_opens{0};
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (!o.clip_read && o.clip == clip.get()) stream_opens++;
        });
        check(rig.mixer.prewarm_stream(clip), "stream prewarm: prewarm_stream accepted");
        check(rig.mixer.prewarm_pending(clip) && !rig.mixer.prewarm_ready(clip),
              "stream prewarm: prewarm_pending true while read is gated");
        bytes->hold = false;
        const bool ready = wait_for([&] { return clip->ready() && rig.mixer.prewarm_ready(clip); });
        check(ready && !rig.mixer.prewarm_pending(clip),
              "stream prewarm: transitions to prewarm_ready once read + prefill complete");

        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        check(s.stream && s.stream->opened() && s.stream->available() >= 4096 && s.stream->capacity() > 4096,
              "stream prewarm: Play() consumes already-opened stream and expands ring (avail=%llu cap=%llu)",
              (unsigned long long)(s.stream ? s.stream->available() : 0),
              (unsigned long long)(s.stream ? s.stream->capacity() : 0));
        check(!rig.mixer.prewarm_ready(clip), "stream prewarm: consumed stream removed from prewarm pool");
        rig.run(4096);
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == 0;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * f)] == clip_l(f);
        check(exact && stream_opens.load() == 1,
              "stream prewarm: plays on very first DSP block from frame 0 with 0 extra opens (s0=%lld opens=%d)",
              (long long)s0, stream_opens.load());
        rig.mixer.stop(s);
        rig.mixer.stop_workers();
    }

    // 2. Non-zero start_frame Play() does NOT consume frame-0 prewarm stream; cancel_prewarm cleans up.
    {
        auto bytes = std::make_shared<LoggedBytes>(bank);
        auto clip = ClipAudio::deferred("stream_nonzero", LoadType::Streaming, 2, 44100, spec.samples,
                                        [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; },
                                        Codec::PCM16);
        RtRig rig(44100);
        check(rig.mixer.prewarm_stream(clip), "stream prewarm (nonzero): queued");
        check(wait_for([&] { return rig.mixer.prewarm_ready(clip); }), "stream prewarm (nonzero): ready");
        Source s;
        s.clip = clip;
        s.start_frame = 20000;
        rig.mixer.play(s);
        check(rig.mixer.prewarm_ready(clip), "stream prewarm (nonzero): frame-0 prewarm kept untouched");
        wait_for([&] { return s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        rig.run(1024);
        check(rig.out[0] == clip_l(20000), "stream prewarm (nonzero): non-zero Play starts at frame 20000");
        rig.mixer.cancel_prewarm(clip);
        check(!rig.mixer.prewarm_ready(clip) && !rig.mixer.prewarm_pending(clip),
              "stream prewarm: cancel_prewarm removes stream from pool");
        rig.mixer.stop(s);
        rig.mixer.stop_workers();
    }

    // 3. Mid-open claim race (Play() while worker is inside Stream::open()): never blocks main thread,
    //    expands ring before publishing kOpened, plays exact with 0 underruns.
    {
        ClipAudio::set_read_ahead(4096, 8 << 20);  // header only so Stream::open reads file
        auto bytes = std::make_shared<HoldBytes>(bank);
        std::string err;
        auto clip = ClipAudio::load("stream_midopen", bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        bytes->waiting = false;
        bytes->hold = true;
        RtRig rig(44100);
        check(rig.mixer.prewarm_stream(clip), "stream prewarm (mid-open): queued");
        check(wait_for([&] { return bytes->waiting.load(); }),
              "stream prewarm (mid-open): worker blocked inside Stream::open()");
        Source s;
        s.clip = clip;
        rig.mixer.play(s);  // must claim Opening -> Claiming without blocking
        check(s.stream && !s.stream->opened(), "stream prewarm (mid-open): Play returned immediately while Opening");
        bytes->hold = false;
        check(wait_for([&] { return s.stream->opened() && s.stream->available() >= 4096; }),
              "stream prewarm (mid-open): worker finished open, expanded ring, and published kOpened");
        check(s.stream->capacity() > 4096,
              "stream prewarm (mid-open): ring expanded to full capacity (%llu)",
              (unsigned long long)s.stream->capacity());
        // Wait for at least 4096 + 1024 frames (or per-block refill) so rendering 4096 frames has lookahead
        // without racing streamer's first post-open refill.
        wait_for([&] { return s.stream->available() >= 5120 || s.stream->producer_done(); });
        rig.run(4096);
        check(rig.first_sound() == 0 && rig.out[0] == clip_l(0) && rig.mixer.stats().underruns.load() == 0,
              "stream prewarm (mid-open): plays exact from frame 0 with 0 underruns");
        rig.mixer.stop(s);
        rig.mixer.stop_workers();
    }

    // 4. Pool cap (kMaxPrewarmedStreams): pre-warming 10 clips evicts oldest 2 cleanly via LRU.
    {
        RtRig rig(44100);
        std::vector<std::shared_ptr<ClipAudio>> clips;
        std::string err;
        for (size_t i = 0; i < Mixer::kMaxPrewarmedStreams + 2; i++) {
            auto bytes = std::make_shared<LoggedBytes>(bank);
            clips.push_back(ClipAudio::load("cap_" + std::to_string(i), bytes, LoadType::Streaming, &err));
            check(rig.mixer.prewarm_stream(clips.back()), "stream prewarm cap: queued clip %llu",
                  (unsigned long long)i);
        }
        check(wait_for([&] {
                  for (size_t i = 2; i < clips.size(); i++)
                      if (!rig.mixer.prewarm_ready(clips[i])) return false;
                  return true;
              }),
              "stream prewarm cap: newest %llu clips ready", (unsigned long long)Mixer::kMaxPrewarmedStreams);
        check(!rig.mixer.prewarm_ready(clips[0]) && !rig.mixer.prewarm_ready(clips[1]),
              "stream prewarm cap: oldest 2 clips evicted from pool");
        rig.mixer.stop_workers();
    }

    // 5. Mid-prefill I/O error during streaming prewarm must propagate failure (prewarm_failed == true,
    //    never falsely prewarm_ready / Loaded).
    {
        ClipAudio::set_read_ahead(4096, 8 << 20);  // header + ~1007 frames only; 4096-frame prefill hits disk
        auto bytes = std::make_shared<LoggedBytes>(bank);
        bytes->fail_past = 4096;  // initial load (4096 B) succeeds; prefill read past 4096 B fails with I/O error!
        std::string err;
        auto clip = ClipAudio::load("prefill_io_fail", bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        check(clip && clip->ready(), "stream prewarm (mid-prefill I/O error): ClipAudio loaded to Ready");
        RtRig rig(44100);
        check(rig.mixer.prewarm_stream(clip), "stream prewarm (mid-prefill I/O error): prewarm_stream accepted");
        check(wait_for([&] { return rig.mixer.prewarm_failed(clip); }),
              "stream prewarm (mid-prefill I/O error): reports prewarm_failed == true");
        check(!rig.mixer.prewarm_ready(clip) && !rig.mixer.prewarm_pending(clip),
              "stream prewarm (mid-prefill I/O error): not falsely ready or pending");
        rig.mixer.stop_workers();
    }
}

void test_urgent_open_priority_over_healthy_rest() {
    std::printf("Urgent stream open priority over healthy top-up rings:\n");
    BankSpec spec;
    spec.samples = 96000;
    const std::vector<uint8_t> bank = make_bank(spec);
    std::string err;
    // Header-only read-ahead so both top-ups and new opens hit the file (not open_cached).
    ClipAudio::set_read_ahead(4096, 8 << 20);
    auto a1_bytes = std::make_shared<HoldBytes>(bank);
    auto a2_bytes = std::make_shared<HoldBytes>(bank);
    auto b_bytes = std::make_shared<LoggedBytes>(bank);
    auto a1 = ClipAudio::load("bgm1", a1_bytes, LoadType::Streaming, &err);
    auto a2 = ClipAudio::load("bgm2", a2_bytes, LoadType::Streaming, &err);
    auto b = ClipAudio::load("cutscene", b_bytes, LoadType::Streaming, &err);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);

    RtRig rig(44100);
    Source sa1, sa2, sb;
    sa1.clip = a1;
    sa1.loop = true;
    sa2.clip = a2;
    sa2.loop = true;
    sb.clip = b;
    rig.mixer.play(sa1);
    rig.mixer.play(sa2);
    wait_for([&] {
        return sa1.stream && sa1.stream->opened() && sa1.stream->available() > 20000 &&
               sa2.stream && sa2.stream->opened() && sa2.stream->available() > 20000;
    });

    // Drain a1 1 block more than a2 so both are healthy (`!low()` -> `rest`) and a1 sorts before a2.
    a1_bytes->waiting = false;
    a1_bytes->hold = true;
    rig.mixer.pause(sa2);
    render_block(rig);
    rig.mixer.unpause(sa2);
    for (int i = 0; i < 6; i++) render_block(rig);
    wait_for([&] { return a1_bytes->waiting.load(); });

    // Hold a2 as a barrier. Play uncached `b` while streamer is inside a1's `rest` fill.
    // Once a1 is released, `open_pending_` must interrupt `rest` and open `b` BEFORE a2's healthy top-up!
    a2_bytes->waiting = false;
    a2_bytes->hold = true;
    rig.mixer.play(sb);
    a1_bytes->hold = false;
    const bool b_opened_before_a2 = wait_for([&] { return sb.stream && sb.stream->opened(); });
    const bool a2_still_held_after_b = wait_for([&] { return a2_bytes->waiting.load(); });
    a2_bytes->hold = false;
    check(b_opened_before_a2 && a2_still_held_after_b && !b->start_cached(0, 4096),
          "urgent open priority: uncached new stream opened ahead of healthy rest top-up (b_opened=%d a2_barrier=%d)",
          int(b_opened_before_a2), int(a2_still_held_after_b));
    rig.mixer.stop(sa1);
    rig.mixer.stop(sa2);
    rig.mixer.stop(sb);
    rig.mixer.stop_workers();
}

void test_late_open_cursor_catchup() {
    std::printf("Late-open cursor catch-up (PlayScheduled, long streams, and short one-shot preservation):\n");

    // One-shots don't expose Source::stream. Each rig here has just one deferred voice.
    // waiting() only changes on render, so wait for the worker's open before advancing DSP time.
    auto wait_for_open = [](RtRig& rig) {
        check(wait_for([&] {
                  int reads, opens;
                  double seconds;
                  rig.mixer.take_worker(reads, opens, seconds);
                  return opens == 1;
              }),
              "deferred voice opened on a worker");
    };

    // 1. Non-looping PlayScheduled + SetScheduledEndTime: catches up phase-locked and ends on exact schedule.
    {
        BankSpec spec;
        spec.samples = 44100;  // 1 s @ 44100 Hz
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("sched_nonloop", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s, Mixer::When::AtDsp, 4096.0 / 44100.0);
        rig.mixer.set_scheduled_end(s, (4096.0 + 16384.0) / 44100.0);  // ends at output frame 20480
        rig.run(10240);  // 6144 frames past due
        gated->open_all = true;
        wait_for([&] { return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        for (int b = 0; b < 16; b++) {
            wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == 10240;
        for (int64_t f = 0; exact && f < 10240; f++) exact = rig.out[size_t(2 * (10240 + f))] == clip_l(6144 + f);
        bool silent_after_end = true;
        for (int64_t i = 20480; i < int64_t(rig.out.size() / 2); i++)
            if (rig.out[size_t(2 * i)] != 0.0f) silent_after_end = false;
        check(exact && silent_after_end && !rig.mixer.is_playing(s) && rig.mixer.stats().underruns.load() == 0,
              "catch-up non-looping PlayScheduled + end: phase-locked from clip frame 6144 to 16384, silent after 20480 "
              "(s0=%lld exact=%d silent_end=%d underruns=%llu)",
              (long long)s0, int(exact), int(silent_after_end), (unsigned long long)rig.mixer.stats().underruns.load());
        rig.mixer.stop_workers();
    }

    // 2. Looping PlayScheduled wrapping modulo clip length across multiple periods.
    {
        BankSpec spec;
        spec.samples = 4000;
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * (f % spec.samples))]) / 32768.0f; };
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("sched_loop", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        s.loop = true;
        rig.mixer.play(s, Mixer::When::AtDsp, 2048.0 / 44100.0);
        rig.run(12288);  // missed = 10240 -> 10240 % 4000 = 2240
        gated->open_all = true;
        wait_for_open(rig);
        for (int b = 0; b < 8; b++) {
            // A fully cached PCM loop refills on render, even when the ring is empty.
            if (s.stream && s.stream->streamer_filled())
                check(wait_for([&] { return s.stream->available() >= 1024; }), "scheduled loop refilled");
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == 12288;
        for (int64_t f = 0; exact && f < 6000; f++) exact = rig.out[size_t(2 * (12288 + f))] == clip_l(10240 + f);
        check(exact && rig.mixer.is_playing(s),
              "catch-up looping PlayScheduled: wraps modulo length (10240 %% 4000 = 2240, s0=%lld exact=%d)",
              (long long)s0, int(exact));
        rig.mixer.stop(s);
        rig.mixer.stop_workers();
    }

    // 3. Non-looping PlayScheduled opening completely past clip end stops cleanly with 0 audio.
    {
        BankSpec spec;
        spec.samples = 5000;
        const std::vector<uint8_t> bank = make_bank(spec);
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("sched_past_end", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s, Mixer::When::AtDsp, 1024.0 / 44100.0);
        rig.run(8192);  // missed = 7168 >= 5000
        gated->open_all = true;
        wait_for([&] { return clip->ready() && s.stream && s.stream->settled(); });
        rig.run(4096);
        check(!rig.mixer.is_playing(s) && rig.first_sound() < 0,
              "catch-up past-end PlayScheduled: stops cleanly with zero audio (first_sound=%lld)",
              (long long)rig.first_sound());
        rig.mixer.stop_workers();
    }

    // 4. Long unscheduled streaming clip (looping >= 2 s, OR non-looping music >= 10 s) opening late catches up
    //    to missed elapsed frames.
    {
        BankSpec spec;
        spec.samples = 132300;  // 3.0 s @ 44100 Hz (looping)
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("long_loop_stream", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        s.loop = true;
        rig.mixer.play(s);  // due = 0
        rig.run(10240);  // missed = 10240
        gated->open_all = true;
        wait_for([&] { return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        for (int b = 0; b < 6; b++) {
            wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == 10240;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (10240 + f))] == clip_l(10240 + f);
        check(exact && rig.mixer.stats().underruns.load() == 0,
              "catch-up looping streaming clip (>= 2s): catches up phase-locked to frame 10240 (s0=%lld exact=%d)",
              (long long)s0, int(exact));
        rig.mixer.stop(s);
        rig.mixer.stop_workers();
    }
    {
        BankSpec spec;
        spec.samples = 441000;  // 10.0 s @ 44100 Hz (music-length non-looping)
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("long_music_stream", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);  // due = 0
        rig.run(10240);  // missed = 10240
        gated->open_all = true;
        wait_for([&] { return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        for (int b = 0; b < 6; b++) {
            wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == 10240;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (10240 + f))] == clip_l(10240 + f);
        check(exact && rig.mixer.stats().underruns.load() == 0,
              "catch-up music-length non-looping stream (>= 10s): catches up to frame 10240 (s0=%lld exact=%d)",
              (long long)s0, int(exact));
        rig.mixer.stop(s);
        rig.mixer.stop_workers();
    }

    // 5. Unscheduled non-looping SFX (< 10 s, including 0.5 s short and 3.36 s stinger/death SFX) opening late
    //    must stay intact at frame 0 (never chop off the initial attack transient).
    {
        BankSpec spec;
        spec.samples = 22050;  // 0.5 s @ 44100 Hz
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("short_oneshot", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        rig.mixer.play_one_shot(s, clip, 1.0f);
        rig.run(8192);
        gated->open_all = true;
        wait_for_open(rig);
        // Wait for initial fills (~16k+ frames) into the 22,050-frame ring, render 8 blocks so wants_fill()
        // becomes true for the tail, then wait for the full bank to be read before rendering the rest.
        wait_for([&] { return gated->max_end_read.load(std::memory_order_acquire) >= 0x3c + 8 + 16384 * 4; });
        for (int b = 0; b < 8; b++) rig.run(1024);
        wait_for([&] { return gated->max_end_read.load(std::memory_order_acquire) >= bank.size(); });
        for (int b = 0; b < 24 && rig.mixer.is_playing(s); b++) rig.run(1024);
        const int64_t s0 = rig.first_sound();
        bool intact = s0 >= 8192;
        for (int64_t f = 0; intact && f < spec.samples; f++)
            intact = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
        check(intact, "short unscheduled one-shot (< 2s): preserved intact from frame 0 (s0=%lld)", (long long)s0);
        rig.mixer.stop_workers();
    }
    {
        // 5b. Unscheduled non-looping 3.36 s SFX (both Play and PlayOneShot, both CompressedInMemory and Streaming)
        //     delayed by 8 blocks must start at clip frame 0 with attack transient intact.
        BankSpec spec;
        spec.samples = 148176;  // 3.36 s @ 44100 Hz
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
        for (LoadType lt : {LoadType::CompressedInMemory, LoadType::Streaming}) {
            for (bool as_oneshot : {false, true}) {
                auto gated = std::make_shared<GatedBytes>(bank);
                auto clip = ClipAudio::deferred("sfx_3_36s", lt, 2, 44100, spec.samples,
                                                [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
                RtRig rig(44100);
                Source s;
                if (as_oneshot) {
                    rig.mixer.play_one_shot(s, clip, 1.0f);
                } else {
                    s.clip = clip;
                    rig.mixer.play(s);
                }
                rig.run(8192);  // 8 DSP blocks (~186 ms) open delay
                gated->open_all = true;
                wait_for_open(rig);
                for (int b = 0; b < 6; b++) {
                    if (!as_oneshot && s.stream && s.stream->streamer_filled()) {
                        wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
                    }
                    rig.run(1024);
                    if (as_oneshot) std::this_thread::yield();
                }
                const int64_t s0 = rig.first_sound();
                bool intact = s0 >= 8192;
                for (int64_t f = 0; intact && f < 4096; f++)
                    intact = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
                check(intact && (as_oneshot || (s.stream->first_frame() == 0 && s.stream->catch_up_skipped() == 0)),
                      "unscheduled non-looping 3.36 s SFX (%s, %s): attack preserved intact from frame 0 (s0=%lld)",
                      lt == LoadType::Streaming ? "Streaming" : "CompressedInMemory",
                      as_oneshot ? "PlayOneShot" : "Play", (long long)s0);
                rig.mixer.stop(s, true);
                rig.mixer.stop_workers();
            }
        }
    }

    // 6. Paused before open: paused duration is completely excluded from catch-up on both worker and mixer.
    {
        BankSpec spec;
        spec.samples = 16000;
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };

        // 6a. Paused before scheduled start (at 2048), disk opens during pause (at 6144), resumed at 14336:
        //     paused_dur = 12288 shifts due 4096 -> 16384, so it plays from frame 0 at output frame 16384!
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("pause_before_due", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s, Mixer::When::AtDsp, 4096.0 / 44100.0);
        rig.run(2048);
        rig.mixer.pause(s);
        rig.run(4096);  // now = 6144 (past original due 4096, still paused)
        gated->open_all = true;
        wait_for([&] { return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        rig.run(8192);  // now = 14336 (total paused = 12288; even past original clip end if not pause-aware!)
        rig.mixer.unpause(s);
        for (int b = 0; b < 8; b++) {
            wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == 16384;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (16384 + f))] == clip_l(f);
        check(exact && rig.mixer.is_playing(s),
              "catch-up paused before due: excludes paused interval (s0=%lld exact=%d)", (long long)s0, int(exact));
        rig.mixer.stop(s);
        rig.mixer.stop_workers();

        // 6b. Paused AFTER due (2048 frames late), paused for 8192 frames while disk opens, then resumed:
        //     skips ONLY the 2048 unpaused late frames, never the 8192 paused frames.
        auto gated2 = std::make_shared<GatedBytes>(bank);
        auto clip2 = ClipAudio::deferred("pause_after_due", LoadType::Streaming, 2, 44100, spec.samples,
                                         [gated2](std::string*, double*) -> std::shared_ptr<Bytes> { return gated2; });
        RtRig rig2(44100);
        Source s2;
        s2.clip = clip2;
        rig2.mixer.play(s2, Mixer::When::AtDsp, 4096.0 / 44100.0);
        rig2.run(6144);  // 2048 frames past due while waiting on disk
        rig2.mixer.pause(s2);
        rig2.run(4096);  // now = 10240
        gated2->open_all = true;
        wait_for([&] { return clip2->ready() && s2.stream && s2.stream->opened() && s2.stream->available() >= 4096; });
        rig2.run(4096);  // now = 14336 (total paused = 8192)
        rig2.mixer.unpause(s2);
        for (int b = 0; b < 6; b++) {
            wait_for([&] { return s2.stream->available() >= 1024 || s2.stream->producer_done(); });
            rig2.run(1024);
        }
        const int64_t s02 = rig2.first_sound();
        bool exact2 = s02 == 14336;
        for (int64_t f = 0; exact2 && f < 4096; f++) exact2 = rig2.out[size_t(2 * (14336 + f))] == clip_l(2048 + f);
        check(exact2, "catch-up paused after due: skips only unpaused late frames (s0=%lld clip[2048] exact=%d)",
              (long long)s02, int(exact2));
        rig2.mixer.stop(s2);
        rig2.mixer.stop_workers();
    }

    // 7. Bus pitch 0.5x during late-open catch-up (static AND dynamic drop mid-open):
    //    no overshoot, no false past-end discard, exact re-seek when pitch drops dynamically.
    {
        BankSpec spec;
        spec.samples = 10000;
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };

        // 7a. Static 0.5x bus pitch: missed_out = 12288 -> at 1.0x that exceeds length (10000),
        //     but at 0.5x bus pitch missed_clip = 6144 < 10000 so it MUST play from frame 6144!
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("bus_half_static", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        rig.mixer.set_bus(1, 0, 1.0f, 1.0f);
        rig.mixer.set_bus_pitch(1, 0.5f);
        Source s;
        s.clip = clip;
        rig.mixer.set_source_bus(s, 1, 1.0f);
        rig.mixer.play(s, Mixer::When::AtDsp, 2048.0 / 44100.0);
        rig.run(14336);  // missed_out = 12288 -> missed_clip = 6144
        gated->open_all = true;
        wait_for([&] { return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 3856; });
        for (int b = 0; b < 4; b++) rig.run(1024);
        const int64_t s0 = rig.first_sound();
        bool exact_even = s0 == 14336;
        // At 0.5x pitch, every even output sample k (0, 2, 4, ...) lands exactly on clip[6144 + k/2].
        for (int64_t k = 0; exact_even && k < 1024; k += 2)
            exact_even = std::fabs(rig.out[size_t(2 * (14336 + k))] - clip_l(6144 + k / 2)) < 1e-5f;
        check(exact_even && rig.mixer.is_playing(s),
              "catch-up 0.5x bus pitch (static): no overshoot or false past-end discard (s0=%lld exact=%d)",
              (long long)s0, int(exact_even));
        rig.mixer.stop(s);
        rig.mixer.stop_workers();

        // 7b. Dynamic bus pitch drop (1.0x -> 0.5x) AFTER worker already seeked to frame 8192:
        //     mix_block detects remaining < 0 and triggers lock-free worker re-seek back to frame 4096!
        auto gated2 = std::make_shared<GatedBytes>(bank);
        auto clip2 = ClipAudio::deferred("bus_half_dynamic", LoadType::Streaming, 2, 44100, spec.samples,
                                         [gated2](std::string*, double*) -> std::shared_ptr<Bytes> { return gated2; });
        RtRig rig2(44100);
        rig2.mixer.set_bus(1, 0, 1.0f, 1.0f);
        rig2.mixer.set_bus_pitch(1, 1.0f);
        Source s2;
        s2.clip = clip2;
        rig2.mixer.set_source_bus(s2, 1, 1.0f);
        rig2.mixer.play(s2, Mixer::When::AtDsp, 2048.0 / 44100.0);
        rig2.run(10240);  // missed_out = 8192; bus is still 1.0x so worker seeks to frame 8192
        gated2->open_all = true;
        wait_for([&] { return clip2->ready() && s2.stream && s2.stream->opened(); });
        check(s2.stream->first_frame() == 8192,
              "catch-up 0.5x bus pitch (dynamic): worker initially seeked to 8192 at 1.0x (got %lld)",
              (long long)s2.stream->first_frame());
        // Now drop bus pitch to 0.5x before the next mix_block runs! Authoritative target = 4096 (< 8192).
        rig2.mixer.set_bus_pitch(1, 0.5f);
        rig2.run(1024);  // triggers request_reseek(4096) on mixer thread
        wait_for([&] { return s2.stream->opened() && s2.stream->available() >= 4096; });
        for (int b = 0; b < 4; b++) rig2.run(1024);
        const int64_t s02 = rig2.first_sound();
        // After 1 reseek block (now = 11264), missed_out = 11264 - 2048 = 9216 -> missed_clip = 4608!
        const int64_t expected_clip = (s02 - 2048) / 2;
        bool exact_dyn = s02 >= 11264 && expected_clip < spec.samples - 512;
        for (int64_t k = 0; exact_dyn && k < 1024; k += 2)
            exact_dyn = std::fabs(rig2.out[size_t(2 * (s02 + k))] - clip_l(expected_clip + k / 2)) < 1e-5f;
        check(exact_dyn, "catch-up 0.5x bus pitch (dynamic): worker re-seeked cleanly without overshoot (s0=%lld clip=%lld exact=%d)",
              (long long)s02, (long long)expected_clip, int(exact_dyn));
        rig2.mixer.stop(s2);
        rig2.mixer.stop_workers();

        // 7c. Mid-reseek EOF drained() safety: initial open at 8192 reaches EOF (only 1808 frames left < 4096),
        //     then bus pitch drops to 0.5x triggering reseek while disk is held; rendering MULTIPLE blocks mid-reseek
        //     must NOT observe drained() or retire the voice!
        ClipAudio::set_read_ahead(4096, 8 << 20);  // header only so reseek hits HoldBytes
        auto hold_eof = std::make_shared<HoldBytes>(bank);
        hold_eof->hold = true;
        auto clip_eof = ClipAudio::deferred("reseek_eof_hold", LoadType::Streaming, 2, 44100, spec.samples,
                                            [hold_eof](std::string*, double*) -> std::shared_ptr<Bytes> {
                                                return hold_eof;
                                            });
        RtRig rig3(44100);
        rig3.mixer.set_bus(1, 0, 1.0f, 1.0f);
        rig3.mixer.set_bus_pitch(1, 1.0f);
        Source s3;
        s3.clip = clip_eof;
        rig3.mixer.set_source_bus(s3, 1, 1.0f);
        rig3.mixer.play(s3, Mixer::When::AtDsp, 2048.0 / 44100.0);
        rig3.run(10240);  // missed_out = 8192 -> only 1808 frames remain to EOF (10000)
        hold_eof->hold = false;
        wait_for([&] { return clip_eof->ready() && s3.stream && s3.stream->opened() && s3.stream->producer_done(); });
        check(s3.stream->first_frame() == 8192 && s3.stream->producer_done(),
              "mid-reseek EOF: initial prefill reached EOF at 8192 (first=%lld done=%d)",
              (long long)s3.stream->first_frame(), int(s3.stream->producer_done()));
        // Hold disk so reseek blocks in kReseeking, drop bus pitch to 0.5x, and render while kReseeking!
        hold_eof->waiting = false;
        hold_eof->hold = true;
        rig3.mixer.set_bus_pitch(1, 0.5f);
        rig3.run(1024);  // requests kReseeking (target 4096)
        check(wait_for([&] { return hold_eof->waiting.load(); }),
              "mid-reseek EOF: worker reached blocked reseek in HoldBytes");
        // Render 3 more blocks while reseek is actively blocked inside HoldBytes!
        bool stayed_alive = true;
        for (int b = 0; b < 3; b++) {
            rig3.run(1024);
            stayed_alive &= rig3.mixer.is_playing(s3) && !s3.stream->drained() && !s3.stream->producer_done();
        }
        check(stayed_alive,
              "mid-reseek EOF: voice stays alive with !drained() && !producer_done() while reseek is blocked");
        hold_eof->hold = false;
        wait_for([&] { return s3.stream->opened() && s3.stream->available() >= 4096; });
        for (int b = 0; b < 4; b++) rig3.run(1024);
        const int64_t s03 = rig3.first_sound();
        const int64_t exp_clip3 = (s03 - 2048) / 2;
        bool exact3 = s03 >= 14336 && exp_clip3 < spec.samples - 512;
        for (int64_t k = 0; exact3 && k < 512; k += 2)
            exact3 = std::fabs(rig3.out[size_t(2 * (s03 + k))] - clip_l(exp_clip3 + k / 2)) < 1e-5f;
        check(exact3, "mid-reseek EOF: resumes cleanly once reseek completes (s0=%lld clip=%lld exact=%d)",
              (long long)s03, (long long)exp_clip3, int(exact3));
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        rig3.mixer.stop(s3);
        rig3.mixer.stop_workers();
    }

    // 7d. Zero-pitch hold before open excludes zero-pitch elapsed interval from catch-up.
    {
        BankSpec spec;
        spec.samples = 16000;
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };

        // Zero pitch from the start until past due (now = 10240), then restored to 1.0: starts at frame 0!
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("zero_pitch_start", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        s.pitch = 0.0f;
        rig.mixer.play(s, Mixer::When::AtDsp, 4096.0 / 44100.0);
        rig.run(6144);  // past original due 4096 while held at pitch 0
        gated->open_all = true;
        wait_for([&] { return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096; });
        rig.run(4096);  // now = 10240 (still pitch 0)
        s.pitch = 1.0f;
        rig.mixer.update_params(s);
        for (int b = 0; b < 6; b++) {
            wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
            rig.run(1024);
        }
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == 10240;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (10240 + f))] == clip_l(f);
        check(exact, "catch-up zero-pitch hold (from start): plays from clip[0] on restore (s0=%lld exact=%d)",
              (long long)s0, int(exact));
        rig.mixer.stop(s);
        rig.mixer.stop_workers();

        // Positive pitch until 2048 frames late, then zero pitch for 8192 frames, then restored to 1.0:
        // skips ONLY the 2048 positive-pitch late frames!
        auto gated2 = std::make_shared<GatedBytes>(bank);
        auto clip2 = ClipAudio::deferred("zero_pitch_mid", LoadType::Streaming, 2, 44100, spec.samples,
                                         [gated2](std::string*, double*) -> std::shared_ptr<Bytes> { return gated2; });
        RtRig rig2(44100);
        Source s2;
        s2.clip = clip2;
        rig2.mixer.play(s2, Mixer::When::AtDsp, 4096.0 / 44100.0);
        rig2.run(6144);  // 2048 frames late at pitch 1.0
        s2.pitch = 0.0f;
        rig2.mixer.update_params(s2);
        rig2.run(4096);  // now = 10240
        gated2->open_all = true;
        wait_for([&] { return clip2->ready() && s2.stream && s2.stream->opened() && s2.stream->available() >= 4096; });
        rig2.run(4096);  // now = 14336 (8192 frames held at pitch 0)
        s2.pitch = 1.0f;
        rig2.mixer.update_params(s2);
        for (int b = 0; b < 6; b++) {
            wait_for([&] { return s2.stream->available() >= 1024 || s2.stream->producer_done(); });
            rig2.run(1024);
        }
        const int64_t s02 = rig2.first_sound();
        bool exact2 = s02 == 14336;
        for (int64_t f = 0; exact2 && f < 4096; f++) exact2 = rig2.out[size_t(2 * (14336 + f))] == clip_l(2048 + f);
        check(exact2, "catch-up zero-pitch hold (mid-late): skips only 2048 positive-pitch frames (s0=%lld exact=%d)",
              (long long)s02, int(exact2));
        rig2.mixer.stop(s2);
        rig2.mixer.stop_workers();
    }

    // 7e. Long streaming one-shot started at pitch 1, then set to pitch 0 BEFORE the first mix_block:
    //     advance clock while held at pitch 0, let open complete, then restore pitch 1 -> must start at clip[0]
    //     with zero skipped frames (both source catch_up_gen and zero-pitch mix_block tracking cover one-shots).
    {
        BankSpec spec;
        spec.samples = 132300;  // 3.0 s @ 44100 Hz (>= 2 s long stream)
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("oneshot_zero_pitch", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.pitch = 1.0f;
        rig.mixer.play_one_shot(s, clip, 1.0f);
        // Drop pitch to 0 BEFORE the first mix_block!
        s.pitch = 0.0f;
        rig.mixer.update_params(s);
        rig.run(10240);  // advance 10240 frames while held at pitch 0 and disk gated
        gated->open_all = true;
        // Wait for worker to open the one-shot stream while pitch is still 0 (waiting() drops to 0).
        wait_for([&] {
            rig.run(1024);
            return clip->ready() && rig.mixer.waiting() == 0;
        });
        const int64_t resume_at = rig.mixer.dsp_frames();
        s.pitch = 1.0f;
        rig.mixer.update_params(s);
        for (int b = 0; b < 6; b++) {
            rig.run(1024);
            std::this_thread::yield();
        }
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == resume_at;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
        check(exact, "catch-up long one-shot zero-pitch hold: starts at clip[0] with zero skip (s0=%lld resume=%lld exact=%d)",
              (long long)s0, (long long)resume_at, int(exact));
        rig.mixer.stop(s, true);
        rig.mixer.stop_workers();
    }

    // 8. 1:1 fractional PlayScheduled phase parity between on-time and late-open playback (.4 and .6 fractions).
    for (double frac : {0.4, 0.6}) {
        BankSpec spec;
        spec.samples = 32768;
        const std::vector<uint8_t> bank = make_bank(spec);
        const double sched_time = (4096.0 + frac) / 44100.0;

        // On-time reference rig
        auto bytes_a = std::make_shared<GatedBytes>(bank);
        bytes_a->open_all = true;
        auto clip_a = ClipAudio::deferred("frac_ontime", LoadType::Streaming, 2, 44100, spec.samples,
                                          [bytes_a](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes_a; });
        RtRig rig_a(44100);
        Source sa;
        sa.clip = clip_a;
        rig_a.mixer.play(sa, Mixer::When::AtDsp, sched_time);
        wait_for([&] { return clip_a->ready() && sa.stream && sa.stream->opened() && sa.stream->available() >= 4096; });
        for (int b = 0; b < 16; b++) {
            wait_for([&] { return sa.stream->available() >= 1024 || sa.stream->producer_done(); });
            rig_a.run(1024);
        }

        // Late-open rig (gated until output frame 10240)
        auto bytes_b = std::make_shared<GatedBytes>(bank);
        auto clip_b = ClipAudio::deferred("frac_late", LoadType::Streaming, 2, 44100, spec.samples,
                                          [bytes_b](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes_b; });
        RtRig rig_b(44100);
        Source sb;
        sb.clip = clip_b;
        rig_b.mixer.play(sb, Mixer::When::AtDsp, sched_time);
        rig_b.run(10240);
        bytes_b->open_all = true;
        wait_for([&] { return clip_b->ready() && sb.stream && sb.stream->opened() && sb.stream->available() >= 4096; });
        for (int b = 0; b < 6; b++) {
            wait_for([&] { return sb.stream->available() >= 1024 || sb.stream->producer_done(); });
            rig_b.run(1024);
        }

        bool bit_exact = rig_b.first_sound() == 10240;
        for (int64_t i = 10240; bit_exact && i < 14336; i++)
            bit_exact = (rig_b.out[size_t(2 * i)] == rig_a.out[size_t(2 * i)]) &&
                        (rig_b.out[size_t(2 * i + 1)] == rig_a.out[size_t(2 * i + 1)]);
        check(bit_exact, "fractional 1:1 PlayScheduled parity (+%.1f frame): late-open matches on-time bit-for-bit",
              frac);
        rig_a.mixer.stop(sa);
        rig_b.mixer.stop(sb);
        rig_a.mixer.stop_workers();
        rig_b.mixer.stop_workers();
    }
}

void test_cancel_load_erases_prime_queue() {
    std::printf("cancel_load removes clip from prime_queue_:\n");
    BankSpec spec;
    spec.samples = 16000;
    const std::vector<uint8_t> bank = make_bank(spec);

    // Block loader_ with a gated urgent load, enqueue a streaming clip in prime_queue_, then cancel_load().
    auto blocker_bytes = std::make_shared<HoldBytes>(bank);
    blocker_bytes->hold = true;
    auto blocker = ClipAudio::deferred("prime_cancel_blocker", LoadType::CompressedInMemory, 2, 44100, spec.samples,
                                       [blocker_bytes](std::string*, double*) -> std::shared_ptr<Bytes> {
                                           return blocker_bytes;
                                       });
    RtRig rig(44100);
    rig.mixer.load_clip(blocker, Mixer::LoadPriority::Urgent);
    check(wait_for([&] { return blocker_bytes->waiting.load(); }), "cancel_load prime: loader busy on blocker");

    std::atomic<int> primed_opens{0};
    auto victim = ClipAudio::deferred("prime_cancel_victim", LoadType::Streaming, 2, 44100, spec.samples,
                                      [&primed_opens, bank](std::string*, double*) -> std::shared_ptr<Bytes> {
                                          primed_opens++;
                                          return std::make_shared<MemoryBytes>(bank);
                                      });
    std::weak_ptr<const ClipAudio> weak_victim = victim;
    check(rig.mixer.prime_clip(victim), "cancel_load prime: queued victim into prime_queue_");
    rig.mixer.cancel_load(victim);
    victim.reset();
    check(weak_victim.expired(),
          "cancel_load prime: victim ClipAudio expired immediately while loader is still blocked");

    blocker_bytes->hold = false;
    check(wait_for([&] { return blocker->ready(); }), "cancel_load prime: blocker finished");
    rig.mixer.stop_workers();
    check(primed_opens.load() == 0, "cancel_load prime: cancelled prime clip was never opened (opens=%d)",
          primed_opens.load());
}

void test_unpublished_prefill_not_drained() {
    std::printf("Unpublished prefill & reseek drained state:\n");
    // Short non-looping clip whose entire payload fits in a single prefill: fill() sets finished_=true
    // before state_ transitions to kOpened. While kUnopened or kReseeking, available() is 0, and
    // drained() / producer_done() must remain false so mix_block() never retires it prematurely.
    BankSpec spec;
    spec.codec = Codec::PCM16;
    spec.channels = 2;
    spec.rate_index = 8;  // 44100
    spec.samples = 256;
    const std::vector<uint8_t> bank = make_bank(spec);
    std::string err;
    auto clip = ClipAudio::load("short_unpub", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
    check(bool(clip), "unpublished prefill: loaded short streaming clip");
    if (!clip) return;

    auto st = std::make_shared<Stream>(clip, 0, /*loop=*/false, Stream::Owner::Streamer);
    const Stream::Opening r = st->open(4096, 4096, nullptr, false, 0, /*publish_opened=*/false);
    check(r == Stream::Opening::Opened && !st->opened() && st->available() == 0 && !st->drained() &&
              !st->producer_done(),
          "unpublished prefill: kUnopened with finished_=true reports available=0, drained=false, producer_done=false");

    st->publish_opened();
    check(st->opened() && st->available() == 256 && !st->drained() && st->producer_done(),
          "unpublished prefill: after publish_opened(), available=256, drained=false, producer_done=true");

    std::vector<float> buf(256 * 2);
    const size_t got = st->read(buf.data(), 256);
    check(got == 256 && st->available() == 0 && st->drained(),
          "unpublished prefill: after reading all 256 frames, drained=true");

    // Request reseek on the drained stream: while kReseeking, drained() and producer_done() must be false.
    st->request_reseek(0, 0);
    check(!st->opened() && st->needs_reseek() && st->available() == 0 && !st->drained() && !st->producer_done(),
          "unpublished prefill: kReseeking on finished stream reports available=0, drained=false, producer_done=false");

    check(st->reseek_on_worker(4096) && st->opened() && st->available() == 256 && !st->drained() && st->producer_done(),
          "unpublished prefill: after reseek_on_worker(), stream reopens with 256 frames available");

    // Cancellation during worker reseek must NOT publish kFailed or drained(): SetStream/Stop owns retirement.
    st->request_reseek(0, 0);
    st->cancelled.store(true, std::memory_order_release);
    const bool reseek_cancelled = st->reseek_on_worker(4096);
    check(!reseek_cancelled && !st->opened() && st->needs_reseek() && !st->drained() && !st->producer_done(),
          "unpublished prefill: cancelled reseek leaves stream non-failed and non-drained");

    // In-flight I/O read failure AFTER cancellation during reseek_on_worker() must ALSO not publish kFailed.
    {
        class CancelFailBytes : public Bytes {
        public:
            explicit CancelFailBytes(std::vector<uint8_t> b) : hold(mu_, cv_, false), bytes_(std::move(b)) {}
            uint64_t size() const override { return bytes_.size(); }
            bool in_memory() const override { return false; }
            bool read(uint64_t off, void* dst, size_t len) override {
                if (off > bytes_.size() || len > bytes_.size() - off) return false;
                {
                    std::unique_lock<std::mutex> lock(mu_);
                    if (hold.load(std::memory_order_acquire)) {
                        waiting.store(true, std::memory_order_release);
                        cv_.notify_all();
                        cv_.wait_for(lock, std::chrono::seconds(5),
                                     [&] { return !hold.load(std::memory_order_acquire); });
                    }
                }
                if (fail_reads.load(std::memory_order_acquire)) return false;
                std::memcpy(dst, bytes_.data() + off, len);
                return true;
            }

        private:
            std::mutex mu_;
            std::condition_variable cv_;

        public:
            NotifyingValue<bool> hold;
            std::atomic<bool> waiting{false}, fail_reads{false};

        private:
            std::vector<uint8_t> bytes_;
        };
        BankSpec big;
        big.codec = Codec::PCM16;
        big.channels = 2;
        big.rate_index = 8;
        big.samples = 32768;  // 128 KiB > 32 KiB read-ahead so frame 16384 reads through CancelFailBytes
        auto cf_bytes = std::make_shared<CancelFailBytes>(make_bank(big));
        std::string cf_err;
        auto cf_clip = ClipAudio::load("cancel_fail_reseek", cf_bytes, LoadType::Streaming, &cf_err);
        check(cf_clip && !cf_clip->fully_cached(), "unpublished prefill: loaded clip for cancel-fail reseek");
        if (cf_clip && !cf_clip->fully_cached()) {
            auto cf_st = std::make_shared<Stream>(cf_clip, 0, /*loop=*/false, Stream::Owner::Streamer);
            check(cf_st->open(4096, 4096) == Stream::Opening::Opened, "unpublished prefill: opened cancel-fail stream");
            cf_bytes->hold.store(true, std::memory_order_release);
            cf_st->request_reseek(16384, 0);
            bool worker_ok = true;
            std::thread worker([&] { worker_ok = cf_st->reseek_on_worker(4096); });
            check(wait_for([&] { return cf_bytes->waiting.load(std::memory_order_acquire); }),
                  "unpublished prefill: worker blocked inside reseek_on_worker() I/O");
            // Cancel stream while I/O is in flight, then fail the read.
            cf_st->cancelled.store(true, std::memory_order_release);
            cf_bytes->fail_reads.store(true, std::memory_order_release);
            cf_bytes->hold.store(false, std::memory_order_release);
            worker.join();
            check(!worker_ok && !cf_st->opened() && cf_st->needs_reseek() && !cf_st->drained() &&
                      !cf_st->producer_done(),
                  "unpublished prefill: read failure after in-flight cancel does not publish kFailed or drained()");
        }
    }

    auto failed = std::make_shared<Stream>(clip, 0, /*loop=*/false, Stream::Owner::Streamer);
    failed->fail();
    check(!failed->opened() && failed->available() == 0 && failed->drained() && failed->producer_done(),
          "unpublished prefill: kFailed stream still reports drained=true and producer_done=true");
}

static std::vector<uint8_t> make_pcm16_sine_bank(int samples, int rate_index, int rate_hz, double hz, float amp,
                                                 std::vector<int16_t>& pcm_out) {
    BankSpec spec;
    spec.codec = Codec::PCM16;
    spec.channels = 2;
    spec.rate_index = rate_index;
    spec.samples = samples;
    std::vector<uint8_t> bank = make_bank(spec, &pcm_out);
    // Overwrite PCM payload (tail of bank) with a steep high-frequency sine so any sub-sample slip stands out.
    for (int i = 0; i < samples; i++) {
        const double ph = 2.0 * kPi * hz * double(i) / double(rate_hz);
        pcm_out[size_t(2 * i)] = int16_t(std::lrint(std::sin(ph) * double(amp) * 32767.0));
        pcm_out[size_t(2 * i + 1)] = int16_t(std::lrint(std::cos(ph) * double(amp) * 32767.0));
    }
    const size_t data_bytes = pcm_out.size() * sizeof(int16_t);
    std::memcpy(bank.data() + (bank.size() - data_bytes), pcm_out.data(), data_bytes);
    return bank;
}

static std::vector<uint8_t> make_vorbis_sine_bank(int64_t samples, double hz, float amp) {
    static std::mutex cache_mu;
    static std::map<std::tuple<int64_t, int64_t, int64_t>, std::vector<uint8_t>> cache;
    const auto key = std::make_tuple(samples, std::llround(hz * 100.0), std::llround(double(amp) * 1000.0));
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
    }
    auto put32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
    };
    vorbis_info vi{};
    vorbis_info_init(&vi);
    vorbis_encode_init_vbr(&vi, 2, 44100, 0.5f);
    vorbis_comment vc{};
    vorbis_comment_init(&vc);
    vorbis_dsp_state vd{};
    vorbis_analysis_init(&vd, &vi);
    vorbis_block vb{};
    vorbis_block_init(&vd, &vb);
    ogg_packet id, comment, setup;
    vorbis_analysis_headerout(&vd, &vc, &id, &comment, &setup);
    const uint32_t crc = crc32(setup.packet, size_t(setup.bytes));
    std::vector<uint8_t> data;
    auto drain = [&] {
        while (vorbis_analysis_blockout(&vd, &vb) == 1) {
            vorbis_analysis(&vb, nullptr);
            vorbis_bitrate_addblock(&vb);
            ogg_packet op;
            while (vorbis_bitrate_flushpacket(&vd, &op)) {
                data.push_back(uint8_t(op.bytes & 0xff));
                data.push_back(uint8_t(op.bytes >> 8));
                data.insert(data.end(), op.packet, op.packet + op.bytes);
            }
        }
    };
    for (int64_t at = 0; at < samples; at += 1024) {
        const int n = int(std::min<int64_t>(1024, samples - at));
        float** buf = vorbis_analysis_buffer(&vd, n);
        for (int i = 0; i < n; i++) {
            const double ph = 2.0 * kPi * hz * double(at + i) / 44100.0;
            buf[0][i] = amp * float(std::sin(ph));
            buf[1][i] = amp * float(std::cos(ph));
        }
        vorbis_analysis_wrote(&vd, n);
        drain();
    }
    vorbis_analysis_wrote(&vd, 0);
    drain();
    vorbis_block_clear(&vb);
    vorbis_dsp_clear(&vd);
    vorbis_comment_clear(&vc);
    vorbis_info_clear(&vi);
    std::vector<uint8_t> sh;
    const uint64_t packed = 1ull | 8ull << 1 | 1ull << 5 | uint64_t(samples) << 34;
    put32(sh, uint32_t(packed));
    put32(sh, uint32_t(packed >> 32));
    put32(sh, 0u | 8u << 1 | 11u << 25);
    put32(sh, crc);
    put32(sh, 0);
    std::vector<uint8_t> bank = {'F', 'S', 'B', '5'};
    put32(bank, 1);
    put32(bank, 1);
    put32(bank, uint32_t(sh.size()));
    put32(bank, 0);
    put32(bank, uint32_t(data.size()));
    put32(bank, uint32_t(Codec::Vorbis));
    bank.resize(0x3c, 0);
    bank.insert(bank.end(), sh.begin(), sh.end());
    bank.insert(bank.end(), data.begin(), data.end());
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        cache.emplace(key, bank);
    }
    return bank;
}

void test_virtual_worker_stream_resync() {
    std::printf("Virtualized worker-backed stream resync:\n");
    constexpr int kRate = 44100;
    constexpr int kBlock = 1024;
    auto blocker_clip = ramp_clip("virt_resync_blocker", kRate * 8, kRate, 100);

    // 1. CompressedInMemory Vorbis (MemWorker, non-looping): virtualized past real_voices, then promoted.
    //    Verifies exact elapsed DSP position (including the promotion handoff block), gain ramp, and duration.
    {
        constexpr int64_t kLen = 40000;
        const std::vector<uint8_t> vbank = make_vorbis_bank(kLen, 12000, nullptr);
        std::string err;
        auto clip = ClipAudio::load("virt_resync_mem_vorbis", std::make_shared<MemoryBytes>(vbank),
                                    LoadType::CompressedInMemory, &err);
        const std::vector<float> ref = clip ? decode_all(*clip, 0) : std::vector<float>{};
        check(clip && ref.size() >= size_t(kLen) * 2, "virtual resync (MemWorker): loaded Vorbis reference");
        if (clip && ref.size() >= size_t(kLen) * 2) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.real_voices = 1;
            cfg.virtual_voices = 8;
            cfg.frame_driven = false;
            Mixer m(cfg);

            Source blocker, victim;
            blocker.clip = blocker_clip;
            blocker.priority = 0;
            blocker.loop = true;
            victim.clip = clip;
            victim.priority = 128;
            victim.loop = false;
            m.play(blocker);
            m.play(victim);
            check(wait_for([&] {
                      return blocker.stream && blocker.stream->opened() && victim.stream && victim.stream->opened() &&
                             victim.stream->available() >= size_t(kBlock);
                  }),
                  "virtual resync (MemWorker): both streams opened");

            std::vector<float> out(size_t(kBlock) * 2);
            constexpr int kVirtBlocks = 16;  // 16384 frames (past the 12000-frame noise intro)
            const size_t avail_before = victim.stream->available();
            for (int b = 0; b < kVirtBlocks; b++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(victim.stream->virtual_paused.load() && victim.stream->available() >= avail_before,
                  "virtual resync (MemWorker): virtualized without draining ring (pos=%lld)",
                  (long long)m.position(victim));

            // Stop blocker; block 16 promotes victim, advances cursor across block 16 to 17408, and requests reseek.
            m.stop(blocker);
            m.render(out.data(), kBlock);
            m.collect();
            check(wait_for([&] {
                      return victim.stream->opened() && victim.stream->available() >= size_t(kBlock);
                  }),
                  "virtual resync (MemWorker): worker completed reseek");

            // Render 4 blocks (blocks 17..20) and compare against reference at exact elapsed DSP offset 17408.
            std::vector<float> resumed;
            for (int b = 0; b < 4; b++) {
                check(wait_for([&] {
                          return victim.stream->available() >= size_t(kBlock) || victim.stream->producer_done();
                      }),
                      "virtual resync (MemWorker): stream ready for resumed block %d", b);
                m.render(out.data(), kBlock);
                m.collect();
                resumed.insert(resumed.end(), out.begin(), out.end());
            }
            const int64_t expected_start = int64_t(kVirtBlocks + 1) * kBlock;  // 17408 (includes promotion block)
            float worst_ramp = 0.0f;
            for (int i = 0; i < 64; i++) {
                const float g = float(i + 1) / 64.0f;
                worst_ramp = std::max(worst_ramp, std::fabs(resumed[size_t(2 * i)] - ref[size_t(2 * (expected_start + i))] * g));
                worst_ramp = std::max(worst_ramp, std::fabs(resumed[size_t(2 * i + 1)] - ref[size_t(2 * (expected_start + i) + 1)] * g));
            }
            float worst = 0.0f;
            float peak = 0.0f;
            for (int i = 64; i < 4 * kBlock; i++) {
                const float l = resumed[size_t(2 * i)];
                const float r = resumed[size_t(2 * i + 1)];
                peak = std::max(peak, std::max(std::fabs(l), std::fabs(r)));
                worst = std::max(worst, std::fabs(l - ref[size_t(2 * (expected_start + i))]));
                worst = std::max(worst, std::fabs(r - ref[size_t(2 * (expected_start + i) + 1)]));
            }
            check(worst_ramp < 2e-3f && worst < 2e-3f && peak < 0.05f && m.stats().underruns.load() == 0,
                  "virtual resync (MemWorker): resumed Vorbis matches exact DSP frame %lld (ramp=%.5f worst=%.5f peak=%.4f underruns=%llu)",
                  (long long)expected_start, double(worst_ramp), double(worst), double(peak),
                  (unsigned long long)m.stats().underruns.load());

            // Verify non-looping duration: remaining 40000 - 17408 = 22592 frames (~22.06 blocks); we rendered 4.
            for (int b = 0; b < 17; b++) {
                check(wait_for([&] {
                          return victim.stream->available() >= size_t(kBlock) || victim.stream->producer_done();
                      }),
                      "virtual resync (MemWorker): stream ready for tail block %d", b);
                m.render(out.data(), kBlock);
                m.collect();
            }
            const bool still_alive = m.is_playing(victim);
            for (int b = 0; b < 3; b++) {
                check(wait_for([&] {
                          return victim.stream->available() >= size_t(kBlock) || victim.stream->producer_done();
                      }),
                      "virtual resync (MemWorker): stream ready for end block %d", b);
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(still_alive && !m.is_playing(victim) && m.stats().underruns.load() == 0,
                  "virtual resync (MemWorker): non-looping voice finishes on exact DSP schedule with no truncation");
            m.stop_workers();
        }
    }

    // 2. Fractional phase preservation (non-1:1 pitch = 1.13f) AND scheduled fractional start parity
    //    (pitch = 0.5f, scheduled frame 100 -> k0=99, start_pos=0.5, whole=0) with phase-sensitive 4 kHz
    //    waveforms (0.8 amplitude: 1-sample slip = ~0.45, 0.05-sample slip = ~0.023).
    {
        // 2a. MemWorker Vorbis (4 kHz, amp 0.8, pitch = 1.13f): tolerance 2e-3 << 1-sample error (~0.45).
        constexpr int64_t kLen = 48000;
        const std::vector<uint8_t> vbank = make_vorbis_sine_bank(kLen, 4000.0, 0.8f);
        std::string err;
        auto clip = ClipAudio::load("virt_resync_frac_vorbis", std::make_shared<MemoryBytes>(vbank),
                                    LoadType::CompressedInMemory, &err);
        check(bool(clip), "virtual resync (fractional phase): loaded 4 kHz Vorbis clip");
        if (clip) {
            MixerConfig cfg_ref;
            cfg_ref.rate = kRate;
            cfg_ref.block = kBlock;
            cfg_ref.real_voices = 4;
            cfg_ref.virtual_voices = 8;
            cfg_ref.frame_driven = false;
            Mixer m_ref(cfg_ref);

            MixerConfig cfg_test = cfg_ref;
            cfg_test.real_voices = 1;
            Mixer m_test(cfg_test);

            Source ref_s, blocker, victim;
            ref_s.clip = clip;
            ref_s.pitch = 1.13f;
            ref_s.loop = true;
            blocker.clip = blocker_clip;
            blocker.priority = 0;
            blocker.loop = true;
            victim.clip = clip;
            victim.priority = 128;
            victim.pitch = 1.13f;
            victim.loop = true;

            m_ref.play(ref_s);
            m_test.play(blocker);
            m_test.play(victim);
            check(wait_for([&] {
                      return ref_s.stream && ref_s.stream->opened() && ref_s.stream->available() >= 4096 &&
                             blocker.stream && blocker.stream->opened() && victim.stream && victim.stream->opened() &&
                             victim.stream->available() >= 4096;
                  }),
                  "virtual resync (fractional phase): reference and test streams opened");

            std::vector<float> out_ref(size_t(kBlock) * 2), out_test(size_t(kBlock) * 2);
            for (int b = 0; b < 16; b++) {
                check(wait_for([&] { return ref_s.stream->available() >= size_t(kBlock) * 2; }),
                      "virtual resync (fractional phase): ref ready at block %d", b);
                m_ref.render(out_ref.data(), kBlock);
                m_ref.collect();
                m_test.render(out_test.data(), kBlock);
                m_test.collect();
            }
            // Block 16: promote victim (silent handoff block while reseeking).
            m_test.stop(blocker);
            check(wait_for([&] { return ref_s.stream->available() >= size_t(kBlock) * 2; }),
                  "virtual resync (fractional phase): ref ready at promotion block");
            m_ref.render(out_ref.data(), kBlock);
            m_ref.collect();
            m_test.render(out_test.data(), kBlock);
            m_test.collect();
            check(wait_for([&] { return victim.stream->opened() && victim.stream->available() >= size_t(kBlock) * 2; }),
                  "virtual resync (fractional phase): victim reseek completed");

            // Blocks 17..20: compare against un-virtualized reference at exact same DSP blocks.
            float worst = 0.0f;
            for (int b = 0; b < 4; b++) {
                check(wait_for([&] {
                          return ref_s.stream->available() >= size_t(kBlock) * 2 &&
                                 victim.stream->available() >= size_t(kBlock) * 2;
                      }),
                      "virtual resync (fractional phase): both ready at resumed block %d", b);
                m_ref.render(out_ref.data(), kBlock);
                m_ref.collect();
                m_test.render(out_test.data(), kBlock);
                m_test.collect();
                const int start_i = (b == 0) ? 64 : 0;
                for (int i = start_i; i < kBlock; i++) {
                    worst = std::max(worst, std::fabs(out_test[size_t(2 * i)] - out_ref[size_t(2 * i)]));
                    worst = std::max(worst, std::fabs(out_test[size_t(2 * i + 1)] - out_ref[size_t(2 * i + 1)]));
                }
            }
            check(worst < 2e-3f && m_test.stats().underruns.load() == 0,
                  "virtual resync (fractional phase Vorbis 4 kHz): pitch=1.13 matches un-virtualized ref (worst=%.6f underruns=%llu)",
                  double(worst), (unsigned long long)m_test.stats().underruns.load());
            m_ref.stop(ref_s);
            m_test.stop(victim);
            m_ref.stop_workers();
            m_test.stop_workers();
        }

        // 2b. Scheduled fractional start parity (pitch = 0.5f, scheduled frame 100 -> k0=99, start_pos=0.5, whole=0):
        //     4 kHz amp 0.8 Streaming PCM16 -> bit-exact seek, tolerance 1e-5 (1-sample slip = ~0.45!).
        std::vector<int16_t> sine_pcm;
        const std::vector<uint8_t> sbank = make_pcm16_sine_bank(65536, 8, kRate, 4000.0, 0.8f, sine_pcm);
        auto clip_ref = ClipAudio::load("virt_sched_frac_ref", std::make_shared<LoggedBytes>(sbank),
                                        LoadType::Streaming, &err);
        auto clip_test = ClipAudio::load("virt_sched_frac_test", std::make_shared<LoggedBytes>(sbank),
                                         LoadType::Streaming, &err);
        check(clip_ref && clip_test && !clip_test->fully_cached(),
              "virtual resync (scheduled fractional): loaded 4 kHz Streaming PCM16 clips");
        if (clip_ref && clip_test && !clip_test->fully_cached()) {
            MixerConfig cfg_ref;
            cfg_ref.rate = kRate;
            cfg_ref.block = kBlock;
            cfg_ref.real_voices = 4;
            cfg_ref.virtual_voices = 8;
            cfg_ref.frame_driven = false;
            Mixer m_ref(cfg_ref);

            MixerConfig cfg_test = cfg_ref;
            cfg_test.real_voices = 1;
            Mixer m_test(cfg_test);

            const double sched_sec = 100.0 / double(kRate);
            Source ref_s, blocker, victim;
            ref_s.clip = clip_ref;
            ref_s.pitch = 0.5f;
            ref_s.loop = false;
            blocker.clip = blocker_clip;
            blocker.priority = 0;
            blocker.loop = true;
            victim.clip = clip_test;
            victim.priority = 128;
            victim.pitch = 0.5f;
            victim.loop = false;

            m_ref.play(ref_s, Mixer::When::AtDsp, sched_sec);
            m_test.play(blocker);
            m_test.play(victim, Mixer::When::AtDsp, sched_sec);
            check(wait_for([&] {
                      return ref_s.stream && ref_s.stream->opened() && ref_s.stream->available() >= 4096 &&
                             blocker.stream && blocker.stream->opened() && victim.stream && victim.stream->opened() &&
                             victim.stream->available() >= 4096;
                  }),
                  "virtual resync (scheduled fractional): streams opened");

            std::vector<float> out_ref(size_t(kBlock) * 2), out_test(size_t(kBlock) * 2);
            // Block 0: scheduled frame 100 at pitch 0.5 -> k0=99, start_pos=0.5, whole=0 -> end cursor must be 462!
            m_ref.render(out_ref.data(), kBlock);
            m_ref.collect();
            m_test.render(out_test.data(), kBlock);
            m_test.collect();
            check(m_ref.position(ref_s) == 462 && m_test.position(victim) == 462,
                  "virtual resync (scheduled fractional): block 0 cursor matches real (ref=%lld virt=%lld want=462)",
                  (long long)m_ref.position(ref_s), (long long)m_test.position(victim));

            // Blocks 1..3: remain virtual.
            for (int b = 1; b < 4; b++) {
                check(wait_for([&] { return ref_s.stream->available() >= size_t(kBlock); }),
                      "virtual resync (scheduled fractional): ref ready at block %d", b);
                m_ref.render(out_ref.data(), kBlock);
                m_ref.collect();
                m_test.render(out_test.data(), kBlock);
                m_test.collect();
            }
            // Block 4: promote victim.
            m_test.stop(blocker);
            m_ref.render(out_ref.data(), kBlock);
            m_ref.collect();
            m_test.render(out_test.data(), kBlock);
            m_test.collect();
            check(wait_for([&] { return victim.stream->opened() && victim.stream->available() >= size_t(kBlock); }),
                  "virtual resync (scheduled fractional): reseek completed");

            // Blocks 5..8: bit-exact sample parity (< 1e-5f) after 64-frame gain ramp.
            float worst = 0.0f;
            for (int b = 0; b < 4; b++) {
                check(wait_for([&] {
                          return ref_s.stream->available() >= size_t(kBlock) &&
                                 victim.stream->available() >= size_t(kBlock);
                      }),
                      "virtual resync (scheduled fractional): both ready at resumed block %d", b);
                m_ref.render(out_ref.data(), kBlock);
                m_ref.collect();
                m_test.render(out_test.data(), kBlock);
                m_test.collect();
                const int start_i = (b == 0) ? 64 : 0;
                for (int i = start_i; i < kBlock; i++) {
                    worst = std::max(worst, std::fabs(out_test[size_t(2 * i)] - out_ref[size_t(2 * i)]));
                    worst = std::max(worst, std::fabs(out_test[size_t(2 * i + 1)] - out_ref[size_t(2 * i + 1)]));
                }
            }
            check(worst < 1e-5f && m_test.stats().underruns.load() == 0,
                  "virtual resync (scheduled fractional): 4 kHz PCM16 matches un-virtualized ref bit-exact (worst=%.7f)",
                  double(worst));
            m_ref.stop(ref_s);
            m_test.stop(victim);
            m_ref.stop_workers();
            m_test.stop_workers();
        }
    }

    // 3. File-backed Streaming PCM16 (Streamer): looping wrap while virtual + muted virtual->real transition
    //    + explicit gain ramp check + non-looping EOF while virtual.
    {
        BankSpec spec;
        spec.codec = Codec::PCM16;
        spec.channels = 2;
        spec.rate_index = 8;  // 44100
        spec.samples = 32768;  // 128 KiB > 32 KiB read-ahead so it stays Streamer-owned (!mixer_fills)
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto bytes = std::make_shared<LoggedBytes>(bank);
        std::string err;
        auto clip = ClipAudio::load("virt_resync_stream_pcm", bytes, LoadType::Streaming, &err);
        check(clip && !clip->fully_cached(), "virtual resync (Streamer): loaded non-cached Streaming PCM16 clip");
        if (clip && !clip->fully_cached()) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.real_voices = 1;
            cfg.virtual_voices = 8;
            cfg.frame_driven = false;
            Mixer m(cfg);

            Source blocker, victim;
            blocker.clip = blocker_clip;
            blocker.priority = 0;
            blocker.loop = true;
            victim.clip = clip;
            victim.priority = 128;
            victim.loop = true;
            m.play(blocker);
            m.play(victim);
            check(wait_for([&] {
                      return blocker.stream && blocker.stream->opened() && victim.stream && victim.stream->opened() &&
                             victim.stream->available() >= size_t(kBlock);
                  }),
                  "virtual resync (Streamer): both streams opened");

            std::vector<float> out(size_t(kBlock) * 2);
            // Advance 40 blocks = 40960 frames > 32768 -> wraps to 8192 while virtual.
            constexpr int kWrapBlocks = 40;
            for (int b = 0; b < kWrapBlocks; b++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(victim.stream->virtual_paused.load() && m.is_playing(victim),
                  "virtual resync (Streamer): looping stream stayed virtual past wrap");

            // Promote while muted on block 40 (advances +1024 -> 9216, triggers reseek to 9216).
            victim.mute = true;
            m.update_params(victim);
            m.stop(blocker);
            m.render(out.data(), kBlock);
            m.collect();
            check(wait_for([&] {
                      return victim.stream->opened() && victim.stream->available() >= size_t(kBlock);
                  }),
                  "virtual resync (Streamer): Streamer completed reseek after wrap while muted");

            // Block 41: muted block (consumes 1024 frames from 9216 -> 10240).
            m.render(out.data(), kBlock);
            m.collect();
            // Block 42: unmute and verify exact 64-frame gain ramp + exact samples at 10240.
            victim.mute = false;
            m.update_params(victim);
            check(wait_for([&] { return victim.stream->available() >= size_t(kBlock); }),
                  "virtual resync (Streamer): ring ready for unmuted block");
            m.render(out.data(), kBlock);
            m.collect();

            const int64_t expected_start = (int64_t(kWrapBlocks + 2) * kBlock) % spec.samples;  // 10240
            float worst_ramp = 0.0f;
            for (int i = 0; i < 64; i++) {
                const int64_t idx = (expected_start + i) % spec.samples;
                const float g = float(i + 1) / 64.0f;
                worst_ramp = std::max(worst_ramp, std::fabs(out[size_t(2 * i)] - s16(pcm[size_t(2 * idx)]) * g));
                worst_ramp = std::max(worst_ramp, std::fabs(out[size_t(2 * i + 1)] - s16(pcm[size_t(2 * idx + 1)]) * g));
            }
            float worst = 0.0f;
            for (int i = 64; i < kBlock; i++) {
                const int64_t idx = (expected_start + i) % spec.samples;
                worst = std::max(worst, std::fabs(out[size_t(2 * i)] - s16(pcm[size_t(2 * idx)])));
                worst = std::max(worst, std::fabs(out[size_t(2 * i + 1)] - s16(pcm[size_t(2 * idx + 1)])));
            }
            check(worst_ramp < 1e-5f && worst < 1e-5f && m.stats().underruns.load() == 0,
                  "virtual resync (Streamer): wrapped looping PCM16 matches exact DSP frame %lld (ramp=%.7f worst=%.7f)",
                  (long long)expected_start, double(worst_ramp), double(worst));

            // Non-looping Streaming voice that finishes while virtual ends cleanly without dangling reseek.
            Source short_v;
            short_v.clip = clip;
            short_v.priority = 128;
            short_v.loop = false;
            m.play(blocker);
            m.play(short_v);
            check(wait_for([&] { return short_v.stream && short_v.stream->opened(); }),
                  "virtual resync (Streamer): short non-looping stream opened");
            for (int b = 0; b < 34; b++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(!m.is_playing(short_v) && m.stats().underruns.load() == 0,
                  "virtual resync (Streamer): non-looping stream reaching EOF while virtual finishes cleanly");

            m.stop(blocker);
            m.stop(victim);
            m.stop_workers();
        }
    }

    // 4. Deliberately blocked/delayed reseek on Streamer (HoldBytes):
    //    Verifies (a) moderate delay (in-place ring skip), (b) long delay exceeding ring capacity
    //    (fresh reseek guaranteed to fire even if worker tops up the ring), (c) bounded retries on
    //    persistently slow storage (resumes audio from prefill without stalling indefinitely), and
    //    (d) set_position() during a blocked reseek (cancellation does not retire the voice).
    {
        BankSpec spec;
        spec.codec = Codec::PCM16;
        spec.channels = 2;
        spec.rate_index = 8;  // 44100
        spec.samples = 131072;  // 512 KiB > 32 KiB read-ahead so reads past frame 8192 hit HoldBytes
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto hold_bytes = std::make_shared<HoldBytes>(bank);
        std::string err;
        auto clip = ClipAudio::load("virt_resync_blocked_pcm", hold_bytes, LoadType::Streaming, &err);
        check(clip && !clip->fully_cached(), "virtual resync (blocked): loaded Streaming PCM16 clip");
        if (clip && !clip->fully_cached()) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.real_voices = 1;
            cfg.virtual_voices = 8;
            cfg.stream_buffer_ms = 250;  // ring capacity = 11025 frames (< 12*1024 = 12288)
            cfg.frame_driven = false;
            Mixer m(cfg);

            Source blocker, victim;
            blocker.clip = blocker_clip;
            blocker.priority = 0;
            blocker.loop = true;
            victim.clip = clip;
            victim.priority = 128;
            victim.loop = false;
            m.play(blocker);
            m.play(victim);
            check(wait_for([&] {
                      return blocker.stream && blocker.stream->opened() && victim.stream && victim.stream->opened() &&
                             victim.stream->available() >= 4096;
                  }),
                  "virtual resync (blocked): both streams opened");

            std::vector<float> out(size_t(kBlock) * 2);
            // 4a. Moderate delay (in-place skip): blocks 0..15 virtual (0..16383), promote block 16 (->17408),
            //     hold 2 blocks (17..18 -> 19456), release -> skips 2048 in-place on block 19.
            for (int b = 0; b < 16; b++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            hold_bytes->waiting.store(false);
            hold_bytes->hold.store(true);
            m.stop(blocker);
            m.render(out.data(), kBlock);  // block 16: promotion -> 17408
            m.collect();
            check(wait_for([&] { return hold_bytes->waiting.load(); }),
                  "virtual resync (blocked moderate): streamer blocked inside reseek_on_worker()");
            for (int b = 0; b < 2; b++) {  // blocks 17..18 -> cursor at 19456
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(!victim.stream->opened() && m.position(victim) == 19 * kBlock,
                  "virtual resync (blocked moderate): position advances on DSP clock while blocked (pos=%lld want=%d)",
                  (long long)m.position(victim), 19 * kBlock);

            hold_bytes->hold.store(false);
            // The test renders without pacing. Allow for the two skipped blocks, the resumed
            // block, the next demotion ramp and resampler lookahead before advancing the clock.
            check(wait_for([&] { return victim.stream->opened() && victim.stream->available() >= 4 * kBlock + 2; }),
                  "virtual resync (blocked moderate): delayed reseek ready through the next fade");
            check(victim.stream->first_frame() == 17 * kBlock,
                  "virtual resync (blocked moderate): worker seeked to initial promotion target (%lld == %d)",
                  (long long)victim.stream->first_frame(), 17 * kBlock);
            m.render(out.data(), kBlock);  // block 19 -> exact frame 19456..20479
            m.collect();

            const int64_t mod_start = 19 * kBlock;
            float worst_ramp = 0.0f;
            for (int i = 0; i < 64; i++) {
                const float g = float(i + 1) / 64.0f;
                worst_ramp = std::max(worst_ramp, std::fabs(out[size_t(2 * i)] - s16(pcm[size_t(2 * (mod_start + i))]) * g));
                worst_ramp = std::max(worst_ramp, std::fabs(out[size_t(2 * i + 1)] - s16(pcm[size_t(2 * (mod_start + i) + 1)]) * g));
            }
            float worst = 0.0f;
            for (int i = 64; i < kBlock; i++) {
                worst = std::max(worst, std::fabs(out[size_t(2 * i)] - s16(pcm[size_t(2 * (mod_start + i))])));
                worst = std::max(worst, std::fabs(out[size_t(2 * i + 1)] - s16(pcm[size_t(2 * (mod_start + i) + 1)])));
            }
            check(worst_ramp < 1e-5f && worst < 1e-5f && m.stats().underruns.load() == 0,
                  "virtual resync (blocked moderate): in-place skip lands at exact DSP frame %lld (ramp=%.7f worst=%.7f)",
                  (long long)mod_start, double(worst_ramp), double(worst));

            // 4b. Long delay (> full ring capacity 11025 frames): worker top-ups CANNOT satisfy delta=12288,
            //     so the fresh-reseek branch MUST fire and advance first_frame() to 38 * kBlock.
            m.play(blocker);
            check(wait_for([&] { return blocker.stream && blocker.stream->opened(); }),
                  "virtual resync (blocked long): blocker reopened");
            for (int b = 0; b < 4; b++) {  // blocks 20..23 -> cursor at 24 * 1024
                m.render(out.data(), kBlock);
                m.collect();
            }
            hold_bytes->waiting.store(false);
            hold_bytes->hold.store(true);
            m.stop(blocker);
            m.render(out.data(), kBlock);  // block 24: promotion -> 25 * 1024
            m.collect();
            check(wait_for([&] { return hold_bytes->waiting.load(); }),
                  "virtual resync (blocked long): streamer blocked inside reseek_on_worker()");
            for (int b = 0; b < 12; b++) {  // blocks 25..36 -> cursor at 37 * 1024 (delta = 12288 > capacity 11025)
                m.render(out.data(), kBlock);
                m.collect();
            }
            hold_bytes->hold.store(false);
            // Wait until the ring is completely full (wants_fill() == false) so no ordinary top-up read
            // can race with rearming hold_bytes before block 37 triggers the fresh reseek.
            check(wait_for([&] {
                      return victim.stream->opened() && victim.stream->available() >= victim.stream->capacity();
                  }),
                  "virtual resync (blocked long): stale reseek finished and filled ring");
            check(victim.stream->first_frame() == 25 * kBlock,
                  "virtual resync (blocked long): stale reseek opened at 25*kBlock (%lld)",
                  (long long)victim.stream->first_frame());
            // Block 37: delta=12288 > capacity=11025 -> MUST trigger fresh reseek to 38*kBlock!
            // Hold disk briefly so we can deterministically assert needs_reseek() before worker completes it.
            hold_bytes->waiting.store(false);
            hold_bytes->hold.store(true);
            m.render(out.data(), kBlock);  // block 37 -> triggers fresh reseek to 38 * 1024
            m.collect();
            check(!victim.stream->opened() && victim.stream->needs_reseek(),
                  "virtual resync (blocked long): fresh reseek explicitly triggered when delta exceeds ring capacity");
            check(wait_for([&] { return hold_bytes->waiting.load(); }),
                  "virtual resync (blocked long): streamer entered fresh reseek_on_worker()");
            hold_bytes->hold.store(false);
            check(wait_for([&] { return victim.stream->opened() && victim.stream->available() >= 4096; }),
                  "virtual resync (blocked long): fresh catch-up reseek finished");
            check(victim.stream->first_frame() == 38 * kBlock,
                  "virtual resync (blocked long): first_frame() jumped to fresh reseek target (%lld == %d)",
                  (long long)victim.stream->first_frame(), 38 * kBlock);
            m.render(out.data(), kBlock);  // block 38 -> plays exact DSP frame 38 * 1024
            m.collect();
            const int64_t long_start = 38 * kBlock;
            float worst_long = 0.0f;
            for (int i = 64; i < kBlock; i++) {
                worst_long = std::max(worst_long, std::fabs(out[size_t(2 * i)] - s16(pcm[size_t(2 * (long_start + i))])));
                worst_long = std::max(worst_long, std::fabs(out[size_t(2 * i + 1)] - s16(pcm[size_t(2 * (long_start + i) + 1)])));
            }
            check(worst_long < 1e-5f && m.stats().underruns.load() == 0,
                  "virtual resync (blocked long): fresh reseek lands at exact DSP frame %lld with 0 underruns (worst=%.7f)",
                  (long long)long_start, double(worst_long));

            // 4c. Persistently slow storage: BOTH initial promotion reseek AND the 1 allowed fresh reseek retry
            //     take 12 blocks (> ring capacity). After retries are exhausted, mixer must NOT keep reseeking
            //     forever — it must resume playing directly from the decoded prefill!
            m.play(blocker);
            check(wait_for([&] { return blocker.stream && blocker.stream->opened(); }),
                  "virtual resync (bounded retry): blocker reopened");
            for (int b = 0; b < 4; b++) {  // blocks 39..42 -> cursor at 43 * 1024
                m.render(out.data(), kBlock);
                m.collect();
            }
            hold_bytes->waiting.store(false);
            hold_bytes->hold.store(true);
            m.stop(blocker);
            m.render(out.data(), kBlock);  // block 43: promotion -> reseek #0 to 44 * 1024
            m.collect();
            check(wait_for([&] { return hold_bytes->waiting.load(); }),
                  "virtual resync (bounded retry): blocked on reseek #0");
            for (int b = 0; b < 12; b++) {  // blocks 44..55 -> cursor at 56 * 1024 (delta = 12288 > capacity)
                m.render(out.data(), kBlock);
                m.collect();
            }
            hold_bytes->hold.store(false);
            // Wait for full ring (wants_fill() == false) before rearming hold_bytes so no top-up read
            // can be blocked ahead of fresh reseek #1.
            check(wait_for([&] {
                      return victim.stream->opened() && victim.stream->available() >= victim.stream->capacity();
                  }),
                  "virtual resync (bounded retry): reseek #0 opened and filled ring");
            // Block 56: exhausts kMaxResyncRetries (1) by issuing fresh reseek #1 to 57 * 1024.
            hold_bytes->waiting.store(false);
            hold_bytes->hold.store(true);
            m.render(out.data(), kBlock);
            m.collect();
            check(!victim.stream->opened() && victim.stream->needs_reseek(),
                  "virtual resync (bounded retry): block 56 triggered fresh reseek #1");
            check(wait_for([&] { return hold_bytes->waiting.load(); }),
                  "virtual resync (bounded retry): blocked on fresh reseek #1");
            for (int b = 0; b < 12; b++) {  // blocks 57..68 -> cursor at 69 * 1024 (delta = 12288 > capacity AGAIN)
                m.render(out.data(), kBlock);
                m.collect();
            }
            hold_bytes->hold.store(false);
            check(wait_for([&] { return victim.stream->opened() && victim.stream->available() >= 4096; }),
                  "virtual resync (bounded retry): fresh reseek #1 opened at 57*kBlock");
            const int64_t retry_frame = 57 * kBlock;
            check(victim.stream->first_frame() == retry_frame,
                  "virtual resync (bounded retry): fresh reseek #1 first_frame=%lld want=%lld",
                  (long long)victim.stream->first_frame(), (long long)retry_frame);
            // Block 69: retries exhausted -> must NOT reseek again; must play immediately from retry_frame!
            m.render(out.data(), kBlock);
            m.collect();
            float worst_bounded = 0.0f;
            for (int i = 64; i < kBlock; i++) {
                worst_bounded = std::max(worst_bounded, std::fabs(out[size_t(2 * i)] - s16(pcm[size_t(2 * (retry_frame + i))])));
                worst_bounded = std::max(worst_bounded, std::fabs(out[size_t(2 * i + 1)] - s16(pcm[size_t(2 * (retry_frame + i) + 1)])));
            }
            check(victim.stream->opened() && !victim.stream->needs_reseek() &&
                      victim.stream->first_frame() == retry_frame && worst_bounded < 1e-5f &&
                      m.stats().underruns.load() == 0,
                  "virtual resync (bounded retry): stops retrying after cap and plays prefill at %lld (worst=%.7f underruns=%llu)",
                  (long long)retry_frame, double(worst_bounded), (unsigned long long)m.stats().underruns.load());

            // 4d. set_position() during a blocked reseek: cancelling the old reseeking stream must not
            //     retire the voice before SetStream arrives.
            m.play(blocker);
            check(wait_for([&] { return blocker.stream && blocker.stream->opened(); }),
                  "virtual resync (cancel mid-reseek): blocker reopened");
            for (int b = 0; b < 4; b++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            hold_bytes->waiting.store(false);
            hold_bytes->hold.store(true);
            m.stop(blocker);
            m.render(out.data(), kBlock);  // triggers reseek
            m.collect();
            check(wait_for([&] { return hold_bytes->waiting.load(); }),
                  "virtual resync (cancel mid-reseek): streamer blocked in old reseek");
            std::shared_ptr<Stream> old_stream = victim.stream;
            m.set_position(victim, 90000);
            hold_bytes->hold.store(false);
            check(wait_for([&] { return victim.stream && victim.stream->opened() && victim.stream->available() >= 4096; }),
                  "virtual resync (cancel mid-reseek): replacement stream opened at frame 90000");
            m.render(out.data(), kBlock);
            m.collect();
            check(m.is_playing(victim) && !old_stream->drained(),
                  "virtual resync (cancel mid-reseek): voice survived cancellation and resumed at seek target");

            m.stop(victim);
            m.stop_workers();
        }
    }
}

void test_deferred_compressed_in_memory_catchup() {
    std::printf("Deferred CompressedInMemory late-open cursor catch-up:\n");
    constexpr int kRate = 44100;
    constexpr int kBlock = 1024;

    // 1. Multi-layer alignment: unscheduled long (>= 2 s) CompressedInMemory Vorbis layer 0 delayed ~186 ms
    //    (8 blocks) catches up on MemWorker and stays phase-locked with its PlayScheduled sibling layer 1.
    {
        constexpr int64_t kLen = 132300;  // 3.0 s @ 44100 Hz
        const std::vector<uint8_t> bank0 = make_vorbis_sine_bank(kLen, 440.0, 0.35f);
        const std::vector<uint8_t> bank1 = make_vorbis_sine_bank(kLen, 660.0, 0.35f);
        constexpr int64_t kLayer1Start = 24576;  // ~0.557 s
        const double layer1_sec = double(kLayer1Start) / double(kRate);

        // On-time reference rig (both layers ready before block 0).
        std::string err;
        auto ref_clip0 = ClipAudio::load("cim_ref0", std::make_shared<MemoryBytes>(bank0),
                                         LoadType::CompressedInMemory, &err);
        auto ref_clip1 = ClipAudio::load("cim_ref1", std::make_shared<MemoryBytes>(bank1),
                                         LoadType::CompressedInMemory, &err);
        RtRig rig_ref(kRate);
        Source r0, r1;
        r0.clip = ref_clip0;
        r0.loop = true;
        r1.clip = ref_clip1;
        rig_ref.mixer.play(r0);
        rig_ref.mixer.play(r1, Mixer::When::AtDsp, layer1_sec);
        check(wait_for([&] {
                  return r0.stream && r0.stream->opened() && r0.stream->available() >= 4096 &&
                         r1.stream && r1.stream->opened() && r1.stream->available() >= 4096;
              }),
              "CompressedInMemory catch-up (ref): both Vorbis layers opened");
        bool ref_ready_all = true;
        for (int b = 0; b < 32; b++) {
            ref_ready_all &= wait_for([&] {
                return (r0.stream->available() >= size_t(kBlock) || r0.stream->producer_done()) &&
                       (r1.stream->available() >= size_t(kBlock) || r1.stream->producer_done());
            });
            rig_ref.run(kBlock);
        }
        check(ref_ready_all && rig_ref.mixer.stats().underruns.load() == 0,
              "CompressedInMemory catch-up (ref): all 32 blocks ready with 0 underruns (ready=%d underruns=%llu)",
              int(ref_ready_all), (unsigned long long)rig_ref.mixer.stats().underruns.load());

        // Delayed test rig: layer 0 is deferred CompressedInMemory gated for 8 blocks (~186 ms),
        // while layer 1 is PlayScheduled at ~0.557 s.
        auto gated0 = std::make_shared<GatedBytes>(bank0);
        auto clip0 = ClipAudio::deferred("cim_delayed0", LoadType::CompressedInMemory, 2, kRate, kLen,
                                         [gated0](std::string*, double*) -> std::shared_ptr<Bytes> { return gated0; },
                                         Codec::Vorbis);
        auto clip1 = ClipAudio::load("cim_sched1", std::make_shared<MemoryBytes>(bank1),
                                     LoadType::CompressedInMemory, &err);
        RtRig rig_test(kRate);
        Source s0, s1;
        s0.clip = clip0;
        s0.loop = true;
        s1.clip = clip1;
        rig_test.mixer.play(s0);
        rig_test.mixer.play(s1, Mixer::When::AtDsp, layer1_sec);
        check(wait_for([&] { return s1.stream && s1.stream->opened() && s1.stream->available() >= 4096; }),
              "CompressedInMemory catch-up (delayed): scheduled layer 1 opened on time");
        rig_test.run(8 * kBlock);  // 8192 frames (~186 ms) elapsed while layer 0 waits on loader_
        gated0->open_all = true;
        check(wait_for([&] {
                  return clip0->ready() && s0.stream && s0.stream->opened() && s0.stream->available() >= 4096;
              }),
              "CompressedInMemory catch-up (delayed): layer 0 opened on MemWorker after gate release");
        check(s0.stream->first_frame() == 8 * kBlock && s0.stream->catch_up_skipped() == 8 * kBlock,
              "CompressedInMemory catch-up (delayed): worker seeked layer 0 directly to frame 8192 (first=%lld skip=%lld)",
              (long long)s0.stream->first_frame(), (long long)s0.stream->catch_up_skipped());
        bool delayed_ready_all = true;
        for (int b = 8; b < 32; b++) {
            delayed_ready_all &= wait_for([&] {
                return (s0.stream->available() >= size_t(kBlock) || s0.stream->producer_done()) &&
                       (s1.stream->available() >= size_t(kBlock) || s1.stream->producer_done());
            });
            rig_test.run(kBlock);
        }
        check(delayed_ready_all, "CompressedInMemory catch-up (delayed): all 24 post-open blocks ready before render");

        float worst_solo = 0.0f;
        for (int64_t i = 8 * kBlock; i < kLayer1Start; i++) {
            worst_solo = std::max(worst_solo, std::fabs(rig_test.out[size_t(2 * i)] - rig_ref.out[size_t(2 * i)]));
            worst_solo = std::max(worst_solo, std::fabs(rig_test.out[size_t(2 * i + 1)] - rig_ref.out[size_t(2 * i + 1)]));
        }
        float worst_layered = 0.0f;
        for (int64_t i = kLayer1Start; i < 32 * kBlock; i++) {
            worst_layered = std::max(worst_layered, std::fabs(rig_test.out[size_t(2 * i)] - rig_ref.out[size_t(2 * i)]));
            worst_layered = std::max(worst_layered, std::fabs(rig_test.out[size_t(2 * i + 1)] - rig_ref.out[size_t(2 * i + 1)]));
        }
        check(rig_test.first_sound() == 8 * kBlock && worst_solo < 2e-3f && worst_layered < 2e-3f &&
                  rig_test.mixer.stats().underruns.load() == 0,
              "CompressedInMemory catch-up (multi-layer Vorbis): layer 0 phase-locked to ref solo (%.5f) and "
              "aligned with PlayScheduled layer 1 (%.5f, s0=%lld underruns=%llu)",
              double(worst_solo), double(worst_layered), (long long)rig_test.first_sound(),
              (unsigned long long)rig_test.mixer.stats().underruns.load());
        rig_ref.mixer.stop(r0);
        rig_ref.mixer.stop(r1);
        rig_test.mixer.stop(s0);
        rig_test.mixer.stop(s1);
        rig_ref.mixer.stop_workers();
        rig_test.mixer.stop_workers();
    }

    // 2. Prompt open (<= 1 DSP block, even when mix_block observed !opened() on block 0) starts cleanly
    //    at clip frame 0 without trimming its attack transient; short (< 2 s) CompressedInMemory stays intact too.
    {
        BankSpec spec;
        spec.samples = 132300;  // 3.0 s @ 44100 Hz
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };

        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("cim_prompt_1block", LoadType::CompressedInMemory, 2, kRate, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(kRate);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        rig.run(kBlock);  // exactly 1 DSP block elapsed: waited_for_open == true, now - due == block (not > block)
        gated->open_all = true;
        check(wait_for([&] {
                  return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096;
              }),
              "CompressedInMemory prompt open (1 block): opened after 1 block");
        for (int b = 0; b < 4; b++) rig.run(kBlock);
        const int64_t s0 = rig.first_sound();
        bool intact = s0 == kBlock && s.stream->first_frame() == 0 && s.stream->catch_up_skipped() == 0;
        for (int64_t f = 0; intact && f < 4096; f++)
            intact = rig.out[size_t(2 * (kBlock + f))] == clip_l(f);
        check(intact,
              "CompressedInMemory prompt open (1 block): starts cleanly at clip[0] with transient intact "
              "(s0=%lld first=%lld skip=%lld)",
              (long long)s0, (long long)s.stream->first_frame(), (long long)s.stream->catch_up_skipped());
        rig.mixer.stop(s);
        rig.mixer.stop_workers();

        // Short (< 2 s) deferred CompressedInMemory delayed by 8 blocks: still starts intact at clip[0].
        BankSpec short_spec;
        short_spec.samples = 22050;  // 0.5 s @ 44100 Hz (< 2 s)
        std::vector<int16_t> short_pcm;
        const std::vector<uint8_t> short_bank = make_bank(short_spec, &short_pcm);
        auto short_l = [&](int64_t f) { return float(short_pcm[size_t(2 * f)]) / 32768.0f; };
        auto short_gated = std::make_shared<GatedBytes>(short_bank);
        auto short_clip = ClipAudio::deferred("cim_short_delayed", LoadType::CompressedInMemory, 2, kRate,
                                              short_spec.samples,
                                              [short_gated](std::string*, double*) -> std::shared_ptr<Bytes> {
                                                  return short_gated;
                                              });
        RtRig rig_short(kRate);
        Source ss;
        ss.clip = short_clip;
        rig_short.mixer.play(ss);
        rig_short.run(8 * kBlock);
        short_gated->open_all = true;
        check(wait_for([&] {
                  return short_clip->ready() && ss.stream && ss.stream->opened() && ss.stream->available() >= 4096;
              }),
              "CompressedInMemory short (< 2s): opened after 8-block delay");
        for (int b = 0; b < 24; b++) rig_short.run(kBlock);
        const int64_t ss0 = rig_short.first_sound();
        bool short_intact = ss0 == 8 * kBlock && ss.stream->first_frame() == 0 && ss.stream->catch_up_skipped() == 0;
        for (int64_t f = 0; short_intact && f < short_spec.samples; f++)
            short_intact = rig_short.out[size_t(2 * (ss0 + f))] == short_l(f);
        check(short_intact, "CompressedInMemory short (< 2s): preserved intact from clip[0] despite 8-block delay");
        rig_short.mixer.stop(ss);
        rig_short.mixer.stop_workers();
    }

    // 3. Paused and zero-pitch holds on delayed unscheduled CompressedInMemory voices (>= 2 s) do NOT
    //    advance catch-up during the hold.
    {
        BankSpec spec;
        spec.samples = 132300;  // 3.0 s @ 44100 Hz
        std::vector<int16_t> pcm;
        const std::vector<uint8_t> bank = make_bank(spec, &pcm);
        auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };

        // 3a. Paused from start while delayed 8 blocks -> resumes cleanly at clip[0].
        {
            auto gated = std::make_shared<GatedBytes>(bank);
            auto clip = ClipAudio::deferred("cim_pause_start", LoadType::CompressedInMemory, 2, kRate, spec.samples,
                                            [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
            RtRig rig(kRate);
            Source s;
            s.clip = clip;
            rig.mixer.play(s);
            rig.mixer.pause(s);
            rig.run(4 * kBlock);
            gated->open_all = true;
            check(wait_for([&] {
                      return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096;
                  }),
                  "CompressedInMemory pause hold (start): opened while paused");
            rig.run(4 * kBlock);  // total paused = 8192 frames
            rig.mixer.unpause(s);
            for (int b = 0; b < 4; b++) rig.run(kBlock);
            const int64_t s0 = rig.first_sound();
            bool exact = s0 == 8 * kBlock;
            for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
            check(exact, "CompressedInMemory pause hold (start): starts at clip[0] with zero catch-up (s0=%lld)",
                  (long long)s0);
            rig.mixer.stop(s);
            rig.mixer.stop_workers();
        }

        // 3b. Unpaused late by 3072 frames (> 1 block), then paused for 8192 frames while opening, then unpaused:
        //     skips ONLY the 3072 unpaused late frames, never the 8192 paused frames.
        {
            auto gated = std::make_shared<GatedBytes>(bank);
            auto clip = ClipAudio::deferred("cim_pause_mid", LoadType::CompressedInMemory, 2, kRate, spec.samples,
                                            [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
            RtRig rig(kRate);
            Source s;
            s.clip = clip;
            s.loop = true;
            rig.mixer.play(s);
            rig.run(3 * kBlock);  // 3072 unpaused late frames
            rig.mixer.pause(s);
            rig.run(4 * kBlock);
            gated->open_all = true;
            check(wait_for([&] {
                      return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096;
                  }),
                  "CompressedInMemory pause hold (mid-late): opened while paused");
            rig.run(4 * kBlock);  // total paused = 8192 frames, now = 11264
            rig.mixer.unpause(s);
            for (int b = 0; b < 4; b++) rig.run(kBlock);
            const int64_t s0 = rig.first_sound();
            bool exact = s0 == 11 * kBlock;
            for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (s0 + f))] == clip_l(3 * kBlock + f);
            check(exact,
                  "CompressedInMemory pause hold (mid-late): skips only 3072 unpaused frames (s0=%lld exact=%d)",
                  (long long)s0, int(exact));
            rig.mixer.stop(s);
            rig.mixer.stop_workers();
        }

        // 3c. Zero-pitch hold (from start AND mid-late) on delayed unscheduled CompressedInMemory voice.
        {
            auto gated = std::make_shared<GatedBytes>(bank);
            auto clip = ClipAudio::deferred("cim_zero_pitch_start", LoadType::CompressedInMemory, 2, kRate,
                                            spec.samples,
                                            [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
            RtRig rig(kRate);
            Source s;
            s.clip = clip;
            s.pitch = 0.0f;
            rig.mixer.play(s);
            rig.run(4 * kBlock);
            gated->open_all = true;
            check(wait_for([&] {
                      return clip->ready() && s.stream && s.stream->opened() && s.stream->available() >= 4096;
                  }),
                  "CompressedInMemory zero-pitch hold (start): opened while held at pitch 0");
            rig.run(4 * kBlock);
            s.pitch = 1.0f;
            rig.mixer.update_params(s);
            for (int b = 0; b < 4; b++) rig.run(kBlock);
            const int64_t s0 = rig.first_sound();
            bool exact = s0 == 8 * kBlock;
            for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
            check(exact, "CompressedInMemory zero-pitch hold (start): starts at clip[0] on restore (s0=%lld)",
                  (long long)s0);
            rig.mixer.stop(s);
            rig.mixer.stop_workers();

            auto gated2 = std::make_shared<GatedBytes>(bank);
            auto clip2 = ClipAudio::deferred("cim_zero_pitch_mid", LoadType::CompressedInMemory, 2, kRate,
                                             spec.samples,
                                             [gated2](std::string*, double*) -> std::shared_ptr<Bytes> { return gated2; });
            RtRig rig2(kRate);
            Source s2;
            s2.clip = clip2;
            s2.loop = true;
            rig2.mixer.play(s2);
            rig2.run(3 * kBlock);  // 3072 positive-pitch late frames
            s2.pitch = 0.0f;
            rig2.mixer.update_params(s2);
            rig2.run(4 * kBlock);
            gated2->open_all = true;
            check(wait_for([&] {
                      return clip2->ready() && s2.stream && s2.stream->opened() && s2.stream->available() >= 4096;
                  }),
                  "CompressedInMemory zero-pitch hold (mid-late): opened while held at pitch 0");
            rig2.run(4 * kBlock);  // 8192 zero-pitch frames, now = 11264
            s2.pitch = 1.0f;
            rig2.mixer.update_params(s2);
            for (int b = 0; b < 4; b++) rig2.run(kBlock);
            const int64_t s02 = rig2.first_sound();
            bool exact2 = s02 == 11 * kBlock;
            for (int64_t f = 0; exact2 && f < 4096; f++)
                exact2 = rig2.out[size_t(2 * (s02 + f))] == clip_l(3 * kBlock + f);
            check(exact2,
                  "CompressedInMemory zero-pitch hold (mid-late): skips only 3072 positive-pitch frames (s0=%lld)",
                  (long long)s02);
            rig2.mixer.stop(s2);
            rig2.mixer.stop_workers();
        }
    }
}

void test_silent_voice_virtualization_and_lazy_prefill() {
    constexpr int kRate = 48000;
    constexpr int kBlock = 1024;
    uint32_t crc = 0;
    int64_t samples = 0;
    const std::vector<uint8_t> bank = make_vorbis_bank_custom(2, kRate, 0.4f, kRate * 2, crc, &samples);
    check(!bank.empty() && samples > kRate, "silent virt: encoded 2 s stereo Vorbis clip");
    if (bank.empty()) return;

    std::string err;
    auto clip = ClipAudio::load("silent_virt_vorbis", std::make_shared<MemoryBytes>(bank),
                                LoadType::CompressedInMemory, &err);
    check(clip != nullptr, "silent virt: loaded CompressedInMemory Vorbis clip");
    if (!clip) return;

    // Part A: PlayOnAwake voice started at volume == 0 opens with prefill=0, decodes 0 frames while
    // silent across 20 DSP blocks, and cleanly expands/reseeks when volume becomes > 0.
    {
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.real_voices = 8;
        cfg.virtual_voices = 16;
        cfg.frame_driven = false;
        Mixer m(cfg);

        Source s;
        s.clip = clip;
        s.loop = true;
        s.volume = 0.0f;
        const uint64_t tally_before = decode_tally().frames.load(std::memory_order_relaxed);
        m.play(s);
        check(wait_for([&] { return s.stream && s.stream->opened(); }),
              "silent virt (start-silent): stream opened");
        std::vector<float> out(size_t(kBlock) * 2, 0.0f);
        for (int b = 0; b < 20; ++b) {
            m.render(out.data(), kBlock);
            m.collect();
        }
        const uint64_t tally_after_silent = decode_tally().frames.load(std::memory_order_relaxed);
        check(s.stream->virtual_paused.load() && s.stream->available() == 0 &&
                  tally_after_silent == tally_before && m.position(s) >= 18 * kBlock,
              "silent virt (start-silent): 0 frames decoded while silent (avail=%llu delta=%llu pos=%lld)",
              (unsigned long long)s.stream->available(), (unsigned long long)(tally_after_silent - tally_before),
              (long long)m.position(s));

        // Now raise volume to 1.0: triggers worker reseek + ring expansion and plays audibly with 0 underruns.
        s.volume = 1.0f;
        m.update_params(s);
        m.render(out.data(), kBlock);  // triggers reseek
        m.collect();
        check(wait_for([&] { return s.stream->opened() && s.stream->available() >= size_t(kBlock); }),
              "silent virt (start-silent): worker completed reseek and expanded ring");
        float peak = 0.0f;
        for (int b = 0; b < 6; ++b) {
            wait_for([&] { return s.stream->available() >= size_t(kBlock) || s.stream->producer_done(); });
            m.render(out.data(), kBlock);
            m.collect();
            for (float v : out) peak = std::max(peak, std::fabs(v));
        }
        check(!s.stream->virtual_paused.load() && !s.stream->prefill_skipped() && peak > 0.05f &&
                  m.stats().underruns.load() == 0,
              "silent virt (start-silent): unmuted playback audible with 0 underruns (peak=%.3f underruns=%llu)",
              double(peak), (unsigned long long)m.stats().underruns.load());
        m.stop(s);
        m.render(out.data(), kBlock);
        m.collect();
        m.stop_workers();
    }

    // Part B: Audible voice muted for > kSilentVirtualBlocks virtualizes (stops draining ring & sets
    // virtual_paused), then seamlessly resumes audible playback via worker reseek when unmuted.
    {
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.real_voices = 8;
        cfg.virtual_voices = 16;
        cfg.frame_driven = false;
        Mixer m(cfg);

        Source s;
        s.clip = clip;
        s.loop = true;
        s.volume = 1.0f;
        m.play(s);
        check(wait_for([&] { return s.stream && s.stream->opened() && s.stream->available() >= size_t(kBlock) * 10; }),
              "silent virt (mute): stream opened and prefilled");
        std::vector<float> out(size_t(kBlock) * 2, 0.0f);
        m.render(out.data(), kBlock);
        m.collect();

        // Mute: 1 ramp block + 4 steady silent blocks -> virtualizes on block 5.
        s.mute = true;
        m.update_params(s);
        for (int b = 0; b < 6; ++b) {
            m.render(out.data(), kBlock);
            m.collect();
        }
        check(s.stream->virtual_paused.load(),
              "silent virt (mute): virtual_paused latches after sustained mute");
        const size_t avail_at_virt = s.stream->available();
        for (int b = 0; b < 16; ++b) {
            m.render(out.data(), kBlock);
            m.collect();
        }
        check(s.stream->available() >= avail_at_virt,
              "silent virt (mute): muted voice stops draining ring while virtualized (before=%llu after=%llu)",
              (unsigned long long)avail_at_virt, (unsigned long long)s.stream->available());

        // Unmute: reseeks and produces audio with 0 underruns.
        s.mute = false;
        m.update_params(s);
        m.render(out.data(), kBlock);
        m.collect();
        check(wait_for([&] { return s.stream->opened() && s.stream->available() >= size_t(kBlock); }),
              "silent virt (mute): worker completed reseek on unmute");
        float peak = 0.0f;
        for (int b = 0; b < 6; ++b) {
            wait_for([&] { return s.stream->available() >= size_t(kBlock) || s.stream->producer_done(); });
            m.render(out.data(), kBlock);
            m.collect();
            for (float v : out) peak = std::max(peak, std::fabs(v));
        }
        check(!s.stream->virtual_paused.load() && peak > 0.05f && m.stats().underruns.load() == 0,
              "silent virt (mute): resumed audio audible with 0 underruns (peak=%.3f underruns=%llu)",
              double(peak), (unsigned long long)m.stats().underruns.load());
        m.stop(s);
        m.render(out.data(), kBlock);
        m.collect();
        m.stop_workers();
    }
}

void test_ring_buffer_pool_and_mixer_reuse() {
    std::printf("RingBufferPool unit & Mixer reuse:\n");
    // 1. Direct RingBufferPool behavior: miss -> release -> zero-alloc hit, best-fit sizing,
    //    bounded slot/byte caps, oversize rejection, and clean clear().
    {
        RingBufferPool pool(/*max_buffers=*/3, /*max_floats_per_buffer=*/65536,
                            /*max_total_bytes=*/128 * 1024 * sizeof(float));
        auto b1 = pool.acquire(48000);  // rounds up to 49152 floats (192 KiB)
        const float* ptr1 = b1.data();
        const size_t cap1 = b1.capacity();
        check(b1.size() == 48000 && cap1 >= 48000 && cap1 <= 65536,
              "ring pool: first acquire allocates requested size (%llu, cap %llu)",
              (unsigned long long)b1.size(), (unsigned long long)cap1);
        auto st = pool.stats();
        check(st.acquires == 1 && st.misses == 1 && st.hits == 0 && st.pooled_count == 0,
              "ring pool: first acquire counted as miss");

        // Return b1: must keep it in pool with zero frees.
        uint64_t frees_on_return = 0;
        {
            TrackHeap th;
            pool.release(std::move(b1));
            frees_on_return = th.frees();
        }
        st = pool.stats();
        check(frees_on_return == 0 && st.returns == 1 && st.pooled_count == 1 &&
                  st.pooled_bytes == cap1 * sizeof(float),
              "ring pool: release keeps buffer with 0 frees (pooled=%llu, bytes=%llu)",
              (unsigned long long)st.pooled_count, (unsigned long long)st.pooled_bytes);

        // A tiny request (4096 floats) must NOT steal the 49152-float buffer (> 2x and > 16384).
        auto small = pool.acquire(4096);
        st = pool.stats();
        check(small.size() == 4096 && st.misses == 2 && st.hits == 0 && st.pooled_count == 1,
              "ring pool: tiny request does not steal oversized slab");
        pool.release(std::move(small));

        // Re-acquiring a similar size (44100 floats) reuses ptr1 with ZERO heap allocations!
        uint64_t allocs_on_hit = 0;
        std::vector<float> b2;
        {
            TrackHeap th;
            b2 = pool.acquire(44100);
            allocs_on_hit = th.allocs();
        }
        st = pool.stats();
        check(allocs_on_hit == 0 && b2.data() == ptr1 && b2.size() == 44100 && st.hits == 1,
              "ring pool: best-fit reuse hits exact slab with 0 allocs (allocs=%llu, hits=%llu)",
              (unsigned long long)allocs_on_hit, (unsigned long long)st.hits);

        // Oversize buffer (> max_floats_per_buffer) is dropped outside mutex_.
        auto huge = pool.acquire(80000);
        pool.release(std::move(huge));
        st = pool.stats();
        check(st.dropped_oversize == 1 && st.pooled_count == 1,
              "ring pool: oversize buffer rejected and not retained");

        // Total-byte cap & max_buffers cap: fill pool past max_buffers=3.
        pool.release(std::move(b2));  // pooled: small (4096) + b2 (49152) = 53248 floats
        auto c1 = pool.acquire(24000);  // rounds to 24576 -> miss (not fitting small, b2 is 49152 which IS <= 48000? 49152 > 48000 -> miss!)
        auto c2 = pool.acquire(24000);
        auto c3 = pool.acquire(24000);
        pool.release(std::move(c1));  // 3rd slot -> kept
        pool.release(std::move(c2));  // 4th -> dropped_full
        pool.release(std::move(c3));  // 5th -> dropped_full
        st = pool.stats();
        check(st.pooled_count == 3 && st.dropped_full == 2 &&
                  st.pooled_bytes <= 128 * 1024 * sizeof(float),
              "ring pool: respects max_buffers (pooled=%llu, dropped_full=%llu)",
              (unsigned long long)st.pooled_count, (unsigned long long)st.dropped_full);

        pool.clear();
        st = pool.stats();
        check(st.pooled_count == 0 && st.pooled_bytes == 0,
              "ring pool: clear() releases all pooled buffers");
    }

    // 1b. Independent max_total_bytes cap (hits byte cap well before max_buffers) and competing best-fit choice.
    {
        RingBufferPool byte_pool(/*max_buffers=*/8, /*max_floats_per_buffer=*/65536,
                                 /*max_total_bytes=*/40000 * sizeof(float));
        auto a = byte_pool.acquire(20000);  // rounds to 20480 floats
        auto b = byte_pool.acquire(20000);  // rounds to 20480 floats
        byte_pool.release(std::move(a));    // 20480 <= 40000 -> kept
        byte_pool.release(std::move(b));    // 40960 > 40000 -> dropped despite count=1 < max_buffers=8
        const auto st = byte_pool.stats();
        check(st.pooled_count == 1 && st.dropped_full == 1 && st.pooled_bytes == 20480 * sizeof(float),
              "ring pool: max_total_bytes cap enforced independently of max_buffers (pooled=%llu dropped=%llu bytes=%llu)",
              (unsigned long long)st.pooled_count, (unsigned long long)st.dropped_full,
              (unsigned long long)st.pooled_bytes);
    }
    {
        RingBufferPool fit_pool(/*max_buffers=*/4, /*max_floats_per_buffer=*/65536,
                                /*max_total_bytes=*/256 * 1024 * sizeof(float));
        auto big = fit_pool.acquire(32768);
        auto med = fit_pool.acquire(20480);
        const float* big_ptr = big.data();
        const float* med_ptr = med.data();
        // Insert big FIRST so linear scan encounters it before med; both satisfy [18000, 36000].
        fit_pool.release(std::move(big));
        fit_pool.release(std::move(med));
        uint64_t allocs = 0;
        std::vector<float> picked;
        {
            TrackHeap th;
            picked = fit_pool.acquire(18000);
            allocs = th.allocs();
        }
        check(allocs == 0 && picked.data() == med_ptr && picked.data() != big_ptr && picked.size() == 18000,
              "ring pool: best-fit picks smaller eligible candidate (20480 over 32768) with 0 allocs");
        fit_pool.release(std::move(picked));
    }

    // 2. End-to-end Mixer integration: repeated real-time Vorbis streams reuse pooled rings,
    //    and a Source outliving Mixer destroys cleanly without UAF or leaks.
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(0, 3.0);
        const int64_t want = 44100;  // 1.0 s @ 44.1 kHz
        int64_t samples = 0;
        const std::vector<uint8_t> bank = make_vorbis_bank(want, want / 2, &samples);
        std::string err;
        auto clip = ClipAudio::load("pool_vorbis", std::make_shared<MemoryBytes>(bank),
                                    LoadType::CompressedInMemory, &err);
        check(clip != nullptr, "ring pool mixer: loaded Vorbis clip");
        if (clip) {
            Source surviving_src;  // intentionally outlives Mixer to verify weak_ptr safety
            {
                MixerConfig cfg;
                cfg.rate = 44100;
                cfg.block = 512;
                cfg.frame_driven = false;
                cfg.memory_buffer_ms = 500;
                Mixer m(cfg);
                std::vector<float> out(512 * 2, 0.0f);

                for (int round = 0; round < 6; ++round) {
                    Source s;
                    s.clip = clip;
                    m.play(s);
                    check(wait_for([&] { return s.stream && s.stream->opened(); }),
                          "ring pool mixer: stream opens");
                    m.render(out.data(), 512);
                    m.stop(s);
                    m.render(out.data(), 512);  // applies Stop -> dead_head_
                    m.render(out.data(), 512);  // flushes dead_head_ -> graveyard_head_
                    m.collect();
                    s.stream.reset();
                    // Wait for mem_worker_ to sweep the retired Stream and return its ring to the pool.
                    wait_for([&] { return m.ring_pool_stats().returns >= uint64_t(round + 1); });
                }
                const auto st = m.ring_pool_stats();
                check(st.returns == 6 && st.hits >= 5,
                      "ring pool mixer: streams reuse pooled rings (acquires=%llu hits=%llu returns=%llu)",
                      (unsigned long long)st.acquires, (unsigned long long)st.hits,
                      (unsigned long long)st.returns);

                // Leave one active Source referencing a Stream as Mixer shuts down.
                surviving_src.clip = clip;
                m.play(surviving_src);
                const bool surviving_opened =
                    wait_for([&] { return surviving_src.stream && surviving_src.stream->opened(); });
                check(surviving_opened, "ring pool mixer: surviving stream opened before Mixer shutdown");
                m.stop_workers();
            }
            // Mixer & its RingBufferPool are now destroyed; dropping surviving_src must not crash.
            const bool had_stream = surviving_src.stream != nullptr;
            surviving_src.stream.reset();
            check(had_stream && surviving_src.stream == nullptr,
                  "ring pool mixer: Source outliving Mixer releases cleanly");
        }
    }
}

void test_decode_once_preempted_by_urgent_load() {
    std::printf("decode_once chunked progress & urgent load preemption:\n");
    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    ClipAudio::set_decode_cache(8 * 1024 * 1024, 5.5);

    // Build a 2.0 s Vorbis clip (88200 frames -> ~22 chunks of kDecodePieceFrames=4096; shared with cache).
    const int64_t want = 88200;
    int64_t samples = 0;
    const std::vector<uint8_t> vbank = make_vorbis_bank(want, want / 4, &samples);
    std::string err;
    auto decode_clip = ClipAudio::load("multi_chunk_vorbis", std::make_shared<MemoryBytes>(vbank),
                                       LoadType::CompressedInMemory, &err);
    check(decode_clip != nullptr && decode_clip->length() > Mixer::kDecodePieceFrames * 4,
          "decode preempt: loaded multi-chunk Vorbis clip (%lld frames)",
          decode_clip ? (long long)decode_clip->length() : 0LL);

    // Build a small deferred clip whose urgent load will be enqueued mid-decode.
    BankSpec spec;
    spec.samples = 2048;
    const std::vector<uint8_t> urgent_bank = make_bank(spec);
    std::atomic<bool> urgent_loaded_before_decode_done{false};
    std::atomic<bool> decode_finished{false};
    std::atomic<int> decode_steps{0};
    auto urgent_clip = ClipAudio::deferred(
        "urgent_during_decode", LoadType::CompressedInMemory, 2, 44100, spec.samples,
        [&](std::string*, double*) -> std::shared_ptr<Bytes> {
            if (!decode_finished.load(std::memory_order_acquire))
                urgent_loaded_before_decode_done.store(true, std::memory_order_release);
            return std::make_shared<MemoryBytes>(urgent_bank);
        });

    if (decode_clip) {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.block = 512;
        cfg.frame_driven = false;
        cfg.worker_idle_ms = 500;  // keep idle streamer from clearing streams_low_ during the preemption check
        Mixer m(cfg);

        std::atomic<bool> enqueued_urgent{false};
        std::atomic<bool> urgent_published{false};
        std::atomic<int64_t> enqueue_ns{0};
        m.set_loader_decode_step_hook([&](bool done) {
            decode_steps.fetch_add(1, std::memory_order_relaxed);
            if (!done && !enqueued_urgent.exchange(true, std::memory_order_acq_rel)) {
                // Simulate a low playing stream at the exact moment an urgent load arrives mid-decode:
                // loader_main must yield and dequeue the urgent load immediately without a 100 ms
                // give_way() sleep between step_decode and re-checking load_queue_.
                m.set_streams_low_for_test(true);
                m.load_clip(urgent_clip, Mixer::LoadPriority::Urgent);
                enqueue_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count(),
                                 std::memory_order_relaxed);
                urgent_published.store(true, std::memory_order_release);
            }
            if (done) decode_finished.store(true, std::memory_order_release);
        });

        // Two plays within the repeat window trigger decode_once on loader_.
        Source s1, s2;
        s1.clip = decode_clip;
        s2.clip = decode_clip;
        m.play(s1);
        m.play(s2);

        const bool hook_fired = wait_for([&] { return urgent_published.load(std::memory_order_acquire); });
        // While streams_low_ is STILL true, loader_main must pop urgent_clip off load_queue_ promptly
        // (within 50 ms of enqueue — a give_way() sleep in the step branch would stall this for >= 100 ms).
        bool dequeued_promptly = false;
        if (hook_fired) {
            const auto deadline = std::chrono::steady_clock::time_point(
                                      std::chrono::nanoseconds(enqueue_ns.load(std::memory_order_relaxed))) +
                                  std::chrono::milliseconds(50);
            for (;;) {
                if (m.urgent_load_queue_size_for_test() == 0) {
                    dequeued_promptly = (std::chrono::steady_clock::now() <= deadline);
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline) break;
                std::this_thread::yield();
            }
        }
        m.set_streams_low_for_test(false);

        const bool urgent_ok = wait_for([&] { return urgent_clip->ready(); });
        const bool decode_ok = wait_for([&] { return decode_clip->decoded(); });
        m.set_loader_decode_step_hook(nullptr);
        m.stop(s1);
        m.stop(s2);
        m.stop_workers();

        check(dequeued_promptly,
              "decode preempt: urgent load dequeued promptly while streams_low_ is true (no double give_way)");
        check(urgent_ok && decode_ok && decode_steps.load() > 2,
              "decode preempt: both urgent load and multi-chunk decode finished (steps=%d)",
              decode_steps.load());
        check(urgent_loaded_before_decode_done.load(),
              "decode preempt: urgent load preempted decode_once between kDecodePieceFrames chunks");
    }

    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    ClipAudio::set_decode_cache(0, 3.0);
}

void test_vorbis_dsp_pool_and_reuse() {
    std::printf("VorbisDspPool reuse, bit-exactness, eviction, poisoned drop, MT & Mixer integration:\n");
    // Helper: encode a Vorbis FSB5 bank at an arbitrary sample rate & frequency, returning its parsed Fsb5Sound
    // and raw sound-data bytes (both MemoryBytes and a non-memory Bytes wrapper that forces window_ reads).
    auto build_vorbis_sound = [](int rate, double hz, int64_t want_frames, Fsb5Sound& out_sound,
                                 std::vector<uint8_t>& out_data) -> bool {
        std::vector<int16_t> pcm(size_t(want_frames) * 2);
        for (int64_t i = 0; i < want_frames; ++i) {
            const double t = double(i) / double(rate);
            const float l = float(std::sin(2.0 * 3.14159265358979323846 * hz * t) * 0.6);
            const float r = float(std::cos(2.0 * 3.14159265358979323846 * (hz * 1.25) * t) * 0.5);
            pcm[size_t(i) * 2] = int16_t(std::lrintf(l * 32767.0f));
            pcm[size_t(i) * 2 + 1] = int16_t(std::lrintf(r * 32767.0f));
        }
        vorbis_info vi;
        vorbis_info_init(&vi);
        if (vorbis_encode_init_vbr(&vi, 2, rate, 0.7f) != 0) {
            vorbis_info_clear(&vi);
            return false;
        }
        vorbis_comment vc;
        vorbis_comment_init(&vc);
        vorbis_dsp_state vd;
        vorbis_block vb;
        vorbis_analysis_init(&vd, &vi);
        vorbis_block_init(&vd, &vb);
        ogg_packet h_id, h_comm, h_code;
        vorbis_analysis_headerout(&vd, &vc, &h_id, &h_comm, &h_code);
        const uint32_t setup_crc = crc32(h_code.packet, size_t(h_code.bytes));

        out_data.clear();
        std::vector<VorbisSeekEntry> seek_table;
        int64_t total_samples = 0;
        const int64_t seek_stride = rate / 4;
        int64_t next_seek = seek_stride;
        auto emit_blocks = [&] {
            while (vorbis_analysis_blockout(&vd, &vb) == 1) {
                vorbis_analysis(&vb, nullptr);
                vorbis_bitrate_addblock(&vb);
                ogg_packet op;
                while (vorbis_bitrate_flushpacket(&vd, &op)) {
                    if (op.granulepos >= next_seek) {
                        seek_table.push_back(VorbisSeekEntry{uint32_t(op.granulepos), uint32_t(out_data.size())});
                        next_seek = op.granulepos + seek_stride;
                    }
                    const uint16_t sz = uint16_t(op.bytes);
                    out_data.push_back(uint8_t(sz & 0xff));
                    out_data.push_back(uint8_t(sz >> 8));
                    out_data.insert(out_data.end(), op.packet, op.packet + op.bytes);
                    if (op.granulepos > total_samples) total_samples = op.granulepos;
                }
            }
        };
        for (int64_t at = 0; at < want_frames; at += 1024) {
            const int n = int(std::min<int64_t>(1024, want_frames - at));
            float** buf = vorbis_analysis_buffer(&vd, n);
            for (int i = 0; i < n; ++i) {
                buf[0][i] = float(pcm[size_t(at + i) * 2]) / 32768.0f;
                buf[1][i] = float(pcm[size_t(at + i) * 2 + 1]) / 32768.0f;
            }
            vorbis_analysis_wrote(&vd, n);
            emit_blocks();
        }
        vorbis_analysis_wrote(&vd, 0);
        emit_blocks();
        out_data.push_back(0);
        out_data.push_back(0);
        vorbis_block_clear(&vb);
        vorbis_dsp_clear(&vd);
        vorbis_comment_clear(&vc);
        vorbis_info_clear(&vi);

        out_sound = Fsb5Sound{};
        out_sound.codec = Codec::Vorbis;
        out_sound.channels = 2;
        out_sound.rate = rate;
        out_sound.samples = total_samples > 0 ? std::min(total_samples, want_frames) : want_frames;
        out_sound.data_size = out_data.size();
        out_sound.vorbis_crc = setup_crc;
        out_sound.vorbis_seek = std::move(seek_table);
        return true;
    };

    // Non-memory Bytes wrapper so VorbisDecoder exercises its 128 KiB window_ path.
    struct WindowedBytes final : Bytes {
        explicit WindowedBytes(std::vector<uint8_t> b) : bytes_(std::move(b)) {}
        uint64_t size() const override { return bytes_.size(); }
        bool read(uint64_t offset, void* dst, size_t len) override {
            if (offset > bytes_.size() || len > bytes_.size() - offset) return false;
            std::memcpy(dst, bytes_.data() + offset, len);
            return true;
        }
        bool in_memory() const override { return false; }
        std::vector<uint8_t> bytes_;
    };

    Fsb5Sound snd_a, snd_b, snd_c;
    std::vector<uint8_t> data_a, data_b, data_c;
    check(build_vorbis_sound(44100, 440.0, 22050, snd_a, data_a) &&
              build_vorbis_sound(44100, 880.0, 22050, snd_b, data_b) &&
              build_vorbis_sound(48000, 660.0, 24000, snd_c, data_c),
          "vorbis pool: encoded 3 distinct Vorbis clips (2 setups)");
    auto mem_a = std::make_shared<MemoryBytes>(data_a);
    auto mem_b = std::make_shared<MemoryBytes>(data_b);
    auto mem_c = std::make_shared<MemoryBytes>(data_c);
    auto win_b = std::make_shared<WindowedBytes>(data_b);

    auto decode_all = [](const Fsb5Sound& s, const std::shared_ptr<Bytes>& b, int64_t seek_to = 0) {
        std::string err;
        auto d = make_decoder(s, b, &err);
        std::vector<float> out;
        if (!d) return out;
        if (seek_to > 0 && !d->seek(seek_to)) return out;
        out.resize(size_t(s.samples - seek_to) * size_t(s.channels));
        int64_t got = 0;
        while (got < s.samples - seek_to) {
            const int64_t n = d->read(out.data() + got * s.channels, s.samples - seek_to - got);
            if (n <= 0) break;
            got += n;
        }
        out.resize(size_t(got) * size_t(s.channels));
        return out;
    };

    // 1. Capture ground-truth unpooled reference PCM (RADICAL_AUDIO_VORBIS_SHARED=0).
    // Choose a seek target past the first seek-table entry (nonzero byte offset) so dsp_->seek is exercised.
    constexpr int64_t kSeekTarget = 16000;
    check(!snd_b.vorbis_seek.empty() && int64_t(snd_b.vorbis_seek[0].sample) <= kSeekTarget &&
              snd_b.vorbis_seek[0].offset > 0,
          "vorbis pool: clip B seek table has nonzero byte offset before target %lld (first entry sample=%u off=%u)",
          (long long)kSeekTarget, snd_b.vorbis_seek.empty() ? 0u : snd_b.vorbis_seek[0].sample,
          snd_b.vorbis_seek.empty() ? 0u : snd_b.vorbis_seek[0].offset);
    set_vorbis_shared_for_tests(0);
    const std::vector<float> ref_a = decode_all(snd_a, mem_a);
    const std::vector<float> ref_b = decode_all(snd_b, mem_b);
    const std::vector<float> ref_b_seek = decode_all(snd_b, mem_b, kSeekTarget);
    const std::vector<float> ref_c = decode_all(snd_c, mem_c);
    check(!ref_a.empty() && !ref_b.empty() && !ref_b_seek.empty() && !ref_c.empty() && ref_a != ref_b,
          "vorbis pool: unpooled reference decodes valid & distinct");

    // 2. Pooled reuse: leave clip A mid-stream with unread overlap samples, then reuse its slot for clip B
    //    and verify bit-for-bit identical PCM (full and seeked) with 0 stale state.
    set_vorbis_shared_for_tests(1);
    reset_vorbis_dsp_pool_for_tests(4);
    {
        std::string err;
        auto d_a = make_decoder(snd_a, mem_a, &err);
        check(d_a != nullptr, "vorbis pool: first decoder opens");
        std::vector<float> partial(4096 * 2);
        const int64_t got_a = d_a ? d_a->read(partial.data(), 4096) : 0;
        check(got_a == 4096, "vorbis pool: partial read of clip A succeeded");
        d_a.reset();  // returns dirty mid-stream slot to pool
        const auto st1 = vorbis_dsp_pool_stats();
        check(st1.acquires == 1 && st1.misses == 1 && st1.hits == 0 && st1.returns == 1 && st1.pooled_count == 1,
              "vorbis pool: dirty clip A slot returned to pool (pooled=%llu)",
              (unsigned long long)st1.pooled_count);

        const std::vector<float> pooled_b = decode_all(snd_b, mem_b);
        const auto st2 = vorbis_dsp_pool_stats();
        check(st2.hits == 1 && st2.misses == 1 && st2.pooled_count == 1,
              "vorbis pool: clip B reused clip A's pooled DSP slot (hits=%llu misses=%llu)",
              (unsigned long long)st2.hits, (unsigned long long)st2.misses);
        check(pooled_b.size() == ref_b.size() &&
                  std::memcmp(pooled_b.data(), ref_b.data(), ref_b.size() * sizeof(float)) == 0,
              "vorbis pool: reused slot decodes clip B bit-exact with zero stale state");

        const std::vector<float> pooled_b_seek = decode_all(snd_b, mem_b, kSeekTarget);
        check(pooled_b_seek.size() == ref_b_seek.size() &&
                  std::memcmp(pooled_b_seek.data(), ref_b_seek.data(), ref_b_seek.size() * sizeof(float)) == 0,
              "vorbis pool: reused slot seeked decode (nonzero seek-table offset) is bit-exact");

        // 3. Steady-state zero-alloc during read + seek on BOTH in-memory and windowed (file-backed) hits.
        std::vector<float> scratch(size_t(snd_b.samples) * 2);
        {
            auto d_mem = make_decoder(snd_b, mem_b, &err);
            uint64_t read_allocs = 0, read_frees = 0;
            {
                TrackHeap th;
                int64_t done = 0;
                while (done < snd_b.samples) {
                    const int64_t n = d_mem->read(scratch.data() + done * 2, snd_b.samples - done);
                    if (n <= 0) break;
                    done += n;
                }
                d_mem->seek(kSeekTarget);
                d_mem->read(scratch.data(), 2048);
                read_allocs = th.allocs();
                read_frees = th.frees();
            }
            check(read_allocs == 0 && read_frees == 0,
                  "vorbis pool: in-memory hit read+seek does 0 C++ heap allocs/frees (allocs=%llu frees=%llu)",
                  (unsigned long long)read_allocs, (unsigned long long)read_frees);
        }
        {
            // Warm one windowed slot first, then verify second windowed open reuses the 128 KiB window_ with 0 allocs.
            const std::vector<float> win_first = decode_all(snd_b, win_b);
            check(win_first.size() == ref_b.size() &&
                      std::memcmp(win_first.data(), ref_b.data(), ref_b.size() * sizeof(float)) == 0,
                  "vorbis pool: windowed first decode bit-exact");
            auto d_win = make_decoder(snd_b, win_b, &err);
            uint64_t win_allocs = 0, win_frees = 0;
            {
                TrackHeap th;
                int64_t done = 0;
                while (done < snd_b.samples) {
                    const int64_t n = d_win->read(scratch.data() + done * 2, snd_b.samples - done);
                    if (n <= 0) break;
                    done += n;
                }
                d_win->seek(kSeekTarget);
                d_win->read(scratch.data(), 2048);
                win_allocs = th.allocs();
                win_frees = th.frees();
            }
            check(win_allocs == 0 && win_frees == 0,
                  "vorbis pool: file-backed windowed hit read+seek does 0 C++ heap allocs/frees (allocs=%llu frees=%llu)",
                  (unsigned long long)win_allocs, (unsigned long long)win_frees);
        }
    }

    // 4. Capacity bound & cross-setup LRU eviction.
    reset_vorbis_dsp_pool_for_tests(2);
    {
        std::string err;
        auto d1 = make_decoder(snd_a, mem_a, &err);
        auto d2 = make_decoder(snd_a, mem_a, &err);
        auto d3 = make_decoder(snd_a, mem_a, &err);
        d1.reset();
        d2.reset();
        d3.reset();  // 3rd of same setup exceeds max_slots=2 -> dropped_full
        const auto st_full = vorbis_dsp_pool_stats();
        check(st_full.pooled_count == 2 && st_full.dropped_full == 1 && st_full.evicted == 0,
              "vorbis pool: enforces max_slots=2 on same setup (pooled=%llu dropped_full=%llu)",
              (unsigned long long)st_full.pooled_count, (unsigned long long)st_full.dropped_full);

        // Setup C (48 kHz) arrives when pool holds 2 setup-A slots -> evicts oldest setup-A slot.
        auto dc = make_decoder(snd_c, mem_c, &err);
        dc.reset();
        const auto st_ev = vorbis_dsp_pool_stats();
        check(st_ev.pooled_count == 2 && st_ev.evicted == 1,
              "vorbis pool: cross-setup release evicts oldest other-setup slot (evicted=%llu pooled=%llu)",
              (unsigned long long)st_ev.evicted, (unsigned long long)st_ev.pooled_count);

        // Re-acquiring setup C now hits the pool!
        const std::vector<float> pooled_c = decode_all(snd_c, mem_c);
        const auto st_hit = vorbis_dsp_pool_stats();
        check(st_hit.hits == 1 && pooled_c.size() == ref_c.size() &&
                  std::memcmp(pooled_c.data(), ref_c.data(), ref_c.size() * sizeof(float)) == 0,
              "vorbis pool: evicted-in setup C hits pool and decodes bit-exact");
    }

    // 5. Poisoned decoder (corrupt Vorbis packet -> packet_errors > 0) is NOT returned to pool.
    reset_vorbis_dsp_pool_for_tests(4);
    {
        std::vector<uint8_t> corrupt = {0x04, 0x00, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00};
        Fsb5Sound bad_snd = snd_a;
        bad_snd.data_size = corrupt.size();
        bad_snd.vorbis_seek.clear();
        auto bad_mem = std::make_shared<MemoryBytes>(corrupt);
        std::string err;
        auto d_bad = make_decoder(bad_snd, bad_mem, &err);
        std::vector<float> tmp(512 * 2);
        if (d_bad) d_bad->read(tmp.data(), 512);
        const uint64_t perrs = d_bad ? d_bad->packet_errors() : 0;
        d_bad.reset();
        const auto st_bad = vorbis_dsp_pool_stats();
        check(perrs > 0 && st_bad.dropped_failed == 1 && st_bad.pooled_count == 0,
              "vorbis pool: corrupt decoder dropped, not pooled (packet_errors=%llu dropped_failed=%llu pooled=%llu)",
              (unsigned long long)perrs, (unsigned long long)st_bad.dropped_failed,
              (unsigned long long)st_bad.pooled_count);
    }

    // 6. Multi-threaded stress test: 4 threads concurrently opening, seeking, decoding, and returning
    //    across 2 setups must stay bit-exact with zero races.
    reset_vorbis_dsp_pool_for_tests(8);
    {
        std::atomic<int> mt_mismatches{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < 24; ++i) {
                    const int pick = (t + i) % 3;
                    if (pick == 0) {
                        const auto got = decode_all(snd_a, mem_a);
                        if (got.size() != ref_a.size() ||
                            std::memcmp(got.data(), ref_a.data(), ref_a.size() * sizeof(float)) != 0)
                            mt_mismatches.fetch_add(1);
                    } else if (pick == 1) {
                        const auto got = decode_all(snd_b, mem_b, kSeekTarget);
                        if (got.size() != ref_b_seek.size() ||
                            std::memcmp(got.data(), ref_b_seek.data(), ref_b_seek.size() * sizeof(float)) != 0)
                            mt_mismatches.fetch_add(1);
                    } else {
                        const auto got = decode_all(snd_c, mem_c);
                        if (got.size() != ref_c.size() ||
                            std::memcmp(got.data(), ref_c.data(), ref_c.size() * sizeof(float)) != 0)
                            mt_mismatches.fetch_add(1);
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        const auto st_mt = vorbis_dsp_pool_stats();
        check(mt_mismatches.load() == 0 && st_mt.acquires == 96 && st_mt.hits >= 80 && st_mt.pooled_count <= 8,
              "vorbis pool MT stress: 96 concurrent decodes bit-exact (mismatches=%d hits=%llu pooled=%llu)",
              mt_mismatches.load(), (unsigned long long)st_mt.hits, (unsigned long long)st_mt.pooled_count);
    }

    // 7. End-to-end Mixer integration: BOTH MemWorker (CompressedInMemory) and Streamer (Streaming)
    //    reuse pooled rings AND pooled Vorbis DSP states.
    reset_vorbis_dsp_pool_for_tests(16);
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(0, 3.0);
        int64_t samples = 0;
        const std::vector<uint8_t> bank = make_vorbis_bank(44100, 22050, &samples);
        std::string err;
        auto mem_clip = ClipAudio::load("pool_e2e_mem", std::make_shared<MemoryBytes>(bank),
                                        LoadType::CompressedInMemory, &err);
        auto stream_clip = ClipAudio::load("pool_e2e_stream", std::make_shared<WindowedBytes>(bank),
                                           LoadType::Streaming, &err);
        check(mem_clip != nullptr && stream_clip != nullptr,
              "vorbis+ring pool e2e: loaded CompressedInMemory and Streaming Vorbis clips");
        if (mem_clip && stream_clip) {
            MixerConfig cfg;
            cfg.rate = 44100;
            cfg.block = 512;
            cfg.frame_driven = false;
            cfg.memory_buffer_ms = 500;
            cfg.stream_buffer_ms = 1000;
            Mixer m(cfg);
            std::vector<float> out(512 * 2, 0.0f);

            for (int round = 0; round < 4; ++round) {
                Source sm, ss;
                sm.clip = mem_clip;
                ss.clip = stream_clip;
                m.play(sm);
                m.play(ss);
                check(wait_for([&] {
                          return sm.stream && sm.stream->opened() && ss.stream && ss.stream->opened();
                      }),
                      "vorbis+ring pool e2e: round %d mem+stream voices opened", round);
                m.render(out.data(), 512);
                m.stop(sm);
                m.stop(ss);
                m.render(out.data(), 512);
                m.render(out.data(), 512);
                m.collect();
                sm.stream.reset();
                ss.stream.reset();
                const uint64_t want_returns = uint64_t((round + 1) * 2);
                const bool both_returned = wait_for([&] {
                    return m.ring_pool_stats().returns >= want_returns &&
                           vorbis_dsp_pool_stats().returns >= want_returns;
                });
                check(both_returned,
                      "vorbis+ring pool e2e: round %d returned both rings and Vorbis DSP states (ring=%llu dsp=%llu)",
                      round, (unsigned long long)m.ring_pool_stats().returns,
                      (unsigned long long)vorbis_dsp_pool_stats().returns);
            }
            const auto rp = m.ring_pool_stats();
            const auto vp = vorbis_dsp_pool_stats();
            m.stop_workers();
            check(rp.returns == 8 && rp.hits >= 6,
                  "vorbis+ring pool e2e: both Streamer and MemWorker reused pooled rings (hits=%llu returns=%llu)",
                  (unsigned long long)rp.hits, (unsigned long long)rp.returns);
            check(vp.returns == 8 && vp.hits >= 6,
                  "vorbis+ring pool e2e: both Streamer and MemWorker reused pooled Vorbis DSP states (hits=%llu returns=%llu)",
                  (unsigned long long)vp.hits, (unsigned long long)vp.returns);
        }
    }

    clear_vorbis_dsp_pool();
    check(vorbis_dsp_pool_stats().pooled_count == 0, "vorbis pool: clear_vorbis_dsp_pool() empties pool");
    reset_vorbis_dsp_pool_for_tests(24);
    set_vorbis_shared_for_tests(-1);
}

void test_urgent_load_critical_vs_low_give_way() {
    std::printf("urgent load ignores non-critical streams_low_ (gives way only on streams_critical_):\n");
    // Build a > 256 KiB PCM bank so read_chunked() invokes the yield callback between chunks as well as before read.
    BankSpec spec;
    spec.samples = 160000;  // 160k stereo PCM16 frames = 640 KiB -> 3 chunks of 256 KiB
    const std::vector<uint8_t> big_bank = make_bank(spec);

    std::atomic<int> reads{0};
    auto urgent_clip = ClipAudio::deferred(
        "urgent_big_bank", LoadType::CompressedInMemory, 2, 44100, spec.samples,
        [&](std::string*, double*) -> std::shared_ptr<Bytes> {
            reads.fetch_add(1, std::memory_order_relaxed);
            return std::make_shared<MemoryBytes>(big_bank);
        });

    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.block = 512;
    cfg.frame_driven = false;
    cfg.worker_idle_ms = 500;  // keep idle streamer from overwriting streams_low_/streams_critical_
    Mixer m(cfg);

    // Non-critical streams_low_=true must NOT stall urgent Play reads (would sleep 3 * 100 ms = 300 ms before fix).
    m.set_streams_low_for_test(true);
    m.set_streams_critical_for_test(false);
    const auto t0 = std::chrono::steady_clock::now();
    m.load_clip(urgent_clip, Mixer::LoadPriority::Urgent);
    const bool ready_fast = wait_for([&] { return urgent_clip->ready(); });
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    m.set_streams_low_for_test(false);

    check(ready_fast && reads.load() == 1, "urgent load: completed multi-chunk read while streams_low_=true");
    check(elapsed_ms < 150,
          "urgent load: did not sleep 100 ms/chunk when streams_low_=true & streams_critical_=false (%lld ms)",
          (long long)elapsed_ms);

    // When streams_critical_=true, urgent load still completes cleanly (bounded 20 ms/chunk, never deadlocks).
    auto crit_clip = ClipAudio::deferred(
        "urgent_during_critical", LoadType::CompressedInMemory, 2, 44100, 2048,
        [&](std::string*, double*) -> std::shared_ptr<Bytes> {
            BankSpec small;
            small.samples = 2048;
            return std::make_shared<MemoryBytes>(make_bank(small));
        });
    m.set_streams_critical_for_test(true);
    m.load_clip(crit_clip, Mixer::LoadPriority::Urgent);
    const bool crit_ready = wait_for([&] { return crit_clip->ready(); });
    m.set_streams_critical_for_test(false);
    m.stop_workers();
    check(crit_ready, "urgent load: still progresses cleanly while streams_critical_=true");
}

void test_burst_opens_skip_healthy_rest_and_mem_preempts() {
    std::printf("burst live opens skip healthy rest fills & mem_worker open preempts healthy fills:\n");
    // Build a long file-backed streaming bank (4 s = ~704 KiB > 32 KiB read-ahead) and 6 streaming banks
    // (1 s = ~176 KiB > 32 KiB read-ahead) plus in-memory Vorbis banks.
    BankSpec long_spec;
    long_spec.samples = 44100 * 4;
    const std::vector<uint8_t> long_bank = make_bank(long_spec);
    BankSpec short_spec;
    short_spec.samples = 44100;
    const std::vector<uint8_t> short_bank = make_bank(short_spec);

    std::string err;
    ClipAudio::set_read_ahead(4096, 8 << 20);  // header-only so bgm1/bgm2 refills hit HoldBytes
    auto bgm1_bytes = std::make_shared<HoldBytes>(long_bank);
    auto bgm2_bytes = std::make_shared<HoldBytes>(long_bank);
    auto bgm1 = ClipAudio::load("burst_bgm1", bgm1_bytes, LoadType::Streaming, &err);
    auto bgm2 = ClipAudio::load("burst_bgm2", bgm2_bytes, LoadType::Streaming, &err);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    std::vector<std::shared_ptr<ClipAudio>> sfx;
    for (int i = 0; i < 6; ++i) {
        sfx.push_back(ClipAudio::load(("burst_sfx_" + std::to_string(i)).c_str(),
                                      std::make_shared<LoggedBytes>(short_bank), LoadType::Streaming, &err));
    }

    int64_t vsamp = 0;
    const std::vector<uint8_t> vbank = make_vorbis_bank(44100 * 2, 22050, &vsamp);
    auto vmem_bg =
        ClipAudio::load("mem_bg_vorbis", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
    auto vmem_sfx =
        ClipAudio::load("mem_sfx_vorbis", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
    check(bgm1 && bgm2 && vmem_bg && vmem_sfx, "burst opens: created test clips");

    if (bgm1 && bgm2 && vmem_bg && vmem_sfx) {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.block = 512;
        cfg.frame_driven = false;
        cfg.stream_buffer_ms = 1500;
        cfg.memory_buffer_ms = 500;
        Mixer m(cfg);

        Source s_bgm1, s_bgm2, s_vbg;
        s_bgm1.clip = bgm1;
        s_bgm1.loop = true;
        s_bgm2.clip = bgm2;
        s_bgm2.loop = true;
        s_vbg.clip = vmem_bg;
        s_vbg.loop = true;
        m.play(s_bgm1);
        m.play(s_bgm2);
        m.play(s_vbg);
        check(wait_for([&] {
                  return s_bgm1.stream && s_bgm1.stream->opened() && s_bgm1.stream->available() >= 55000 &&
                         s_bgm2.stream && s_bgm2.stream->opened() && s_bgm2.stream->available() >= 55000 &&
                         s_vbg.stream && s_vbg.stream->opened() && !s_vbg.stream->low();
              }),
              "burst opens: background streaming & mem_worker streams became healthy");
        check(s_bgm1.stream->owner() == Stream::Owner::Streamer && s_vbg.stream->owner() == Stream::Owner::MemWorker,
              "burst opens: background streams owned by Streamer and MemWorker respectively");

        // Drain bgm1 slightly more than bgm2 so both are healthy (`!low()` -> `rest`) and bgm1 sorts before bgm2.
        // Park streamer_ inside bgm1's `rest` fill, then hold bgm2 as a barrier. Queue 6 non-start-cached
        // streaming opens + 3 mem_worker opens, then release bgm1. All 6 streaming opens MUST complete while
        // bgm2 is still held (proving queued live opens skip healthy `rest` fills deterministically!).
        bgm1_bytes->waiting = false;
        bgm1_bytes->hold = true;
        std::vector<float> tmp(512 * 2);
        m.pause(s_bgm2);
        m.render(tmp.data(), 512);
        m.unpause(s_bgm2);
        for (int b = 0; b < 40 && !bgm1_bytes->waiting.load(); ++b) {
            m.render(tmp.data(), 512);
            if (s_bgm1.stream->wants_fill()) bgm1_bytes->wait_waiting(50);
        }
        const bool bgm_parked = bgm1_bytes->waiting.load() && !s_bgm1.stream->low() && !s_bgm2.stream->low();
        bgm2_bytes->waiting = false;
        bgm2_bytes->hold = true;

        // Fire a burst of 6 non-start-cached streaming plays (start_frame=16384 > 32 KiB read-ahead so
        // they go through streamer_main's `opening` queue) + 3 mem_worker plays simultaneously.
        std::vector<Source> burst(6);
        for (int i = 0; i < 6; ++i) {
            burst[i].clip = sfx[i];
            burst[i].start_frame = 16384;
            m.play(burst[i]);
        }
        std::vector<Source> mburst(3);
        for (int i = 0; i < 3; ++i) {
            mburst[i].clip = vmem_sfx;
            m.play(mburst[i]);
        }

        bgm1_bytes->hold = false;

        const bool all_opened = wait_for([&] {
            for (const auto& s : burst)
                if (!s.stream || !s.stream->opened()) return false;
            for (const auto& s : mburst)
                if (!s.stream || !s.stream->opened()) return false;
            return true;
        });
        const bool no_extra_rest_during_burst = !bgm2_bytes->waiting.load();
        bgm2_bytes->hold = false;

        bool owners_ok = true;
        for (const auto& s : burst)
            if (!s.stream || s.stream->owner() != Stream::Owner::Streamer) owners_ok = false;
        for (const auto& s : mburst)
            if (!s.stream || s.stream->owner() != Stream::Owner::MemWorker) owners_ok = false;
        check(all_opened && owners_ok && bgm_parked && no_extra_rest_during_burst,
              "burst opens: all 6 Streamer and 3 MemWorker burst voices opened ahead of held healthy rest fills "
              "(opened=%d owners=%d parked=%d no_rest_stall=%d)",
              int(all_opened), int(owners_ok), int(bgm_parked), int(no_extra_rest_during_burst));

        for (auto& s : burst) m.stop(s);
        for (auto& s : mburst) m.stop(s);
        m.stop(s_bgm1);
        m.stop(s_bgm2);
        m.stop(s_vbg);
        m.stop_workers();
    }
}

void test_vorbis_coarse_seek_bit_exact() {
    std::printf("vorbis coarse seek with cooperative skip yields preserves bit-exact PCM:\n");
    // Build a 1.5 s Vorbis bank with sparse seek entries (every ~0.5 s = 22050 frames), then seek
    // 10000 frames past a seek entry (crossing multiple kSeekYieldFrames=2048 yield points).
    int64_t total = 0;
    const std::vector<uint8_t> vbank = make_vorbis_bank(88200, 22050, &total);
    std::string err;
    auto clip = ClipAudio::load("vorbis_coarse_seek", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
    check(clip != nullptr && clip->length() > 35000, "vorbis coarse seek: loaded clip (%lld frames)",
          clip ? (long long)clip->length() : 0LL);
    if (clip) {
        const int64_t target = 10000;
        const int64_t check_frames = 2048;
        auto seq = clip->open(0);
        auto seeked = clip->open(target);
        check(seq && seeked, "vorbis coarse seek: opened sequential and seeked decoders");
        if (seq && seeked) {
            std::vector<float> ref(size_t(target + check_frames) * 2, 0.0f);
            std::vector<float> got(size_t(check_frames) * 2, 0.0f);
            const int64_t n_ref = seq->read(ref.data(), target + check_frames);
            const int64_t n_got = seeked->read(got.data(), check_frames);
            double max_diff = 0.0;
            for (int64_t i = 0; i < check_frames * 2; ++i)
                max_diff = std::max(max_diff, std::fabs(double(ref[size_t(target * 2 + i)] - got[size_t(i)])));
            check(n_ref == target + check_frames && n_got == check_frames && max_diff < 1e-4,
                  "vorbis coarse seek: decoded output matches sequential decode (max_diff=%.6g)", max_diff);
        }
    }
}

void test_mem_worker_low_fills_and_prewarm_preemption() {
    std::printf("mem_worker low fills never skipped behind short healthy ring & queued prewarm sets mem_open_pending:\n");
    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    ClipAudio::set_decode_cache(0, 3.0);
    std::string err;
    // 1. Short (~0.27 s = 12,000 frames) vs long (~2 s = 88,200 frames) looping compressed Vorbis clips on MemWorker:
    //    short clip has ring capacity ~12,000 (low() < 6,000), long clip has capacity ~22,050 at 500 ms (low() < 11,025).
    //    Even when short clip is healthy with fewer raw frames than the low long clip and new opens arrive continuously,
    //    mem_worker_main must service low_fills before preempting healthy_fills (0 underruns).
    int64_t s_frames = 0, l_frames = 0, sfx_frames = 0;
    const std::vector<uint8_t> short_vbank = make_vorbis_bank(12000, 6000, &s_frames);
    const std::vector<uint8_t> long_vbank = make_vorbis_bank(88200, 22050, &l_frames);
    // Use a <= 2048-frame one-shot (prefill at block=512 is 2048 frames) so its entire body decodes
    // during initial open() and never underruns on its own while still asserting mem_open_pending_.
    const std::vector<uint8_t> sfx_vbank = make_vorbis_bank(1800, 900, &sfx_frames);
    auto short_clip =
        ClipAudio::load("mem_short_loop", std::make_shared<MemoryBytes>(short_vbank), LoadType::CompressedInMemory, &err);
    auto long_clip =
        ClipAudio::load("mem_long_loop", std::make_shared<MemoryBytes>(long_vbank), LoadType::CompressedInMemory, &err);
    auto sfx_clip =
        ClipAudio::load("mem_burst_sfx", std::make_shared<MemoryBytes>(sfx_vbank), LoadType::CompressedInMemory, &err);
    check(short_clip && long_clip && sfx_clip, "mem_worker low+prewarm: created compressed test clips");

    if (short_clip && long_clip && sfx_clip) {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.block = 512;
        cfg.frame_driven = false;
        cfg.memory_buffer_ms = 500;
        Mixer m(cfg);

        Source s_short, s_long, s_gate;
        s_short.clip = short_clip;
        s_short.loop = true;
        s_short.pitch = 0.5f;  // drains half as fast as s_long so s_long enters low() while s_short stays healthy
        s_long.clip = long_clip;
        s_long.loop = true;
        m.play(s_short);
        m.play(s_long);
        check(wait_for([&] {
                  return s_short.stream && s_short.stream->opened() && !s_short.stream->wants_fill() &&
                         s_long.stream && s_long.stream->opened() && !s_long.stream->wants_fill();
              }),
              "mem_worker low fills: both short-ring and long-ring streams initialized healthy");
        check(s_short.stream->capacity() < s_long.stream->capacity(),
              "mem_worker low fills: short ring capacity (%llu) < long ring capacity (%llu)",
              (unsigned long long)s_short.stream->capacity(), (unsigned long long)s_long.stream->capacity());

        // Deterministically freeze mem_worker_ inside its open hook, drain s_long into low() while keeping
        // s_short actively playing and healthy with FEWER raw frames than s_long (and wants_fill() == true),
        // then queue a burst of 6 new MemWorker opens (> kMaxMemOpensPerPass=2) so mem_open_pending_ and
        // more_ready_opens are active. On Pass 2, Priority-1 low_fills MUST top up s_long ahead of both
        // the open burst (capped at 2) and Priority-4 healthy_fills (skipped for s_short while opens remain).
        auto hold_gate = std::make_shared<TestGate>();
        auto pass3_gate = std::make_shared<TestGate>();
        auto hook_calls = std::make_shared<std::atomic<int>>(0);
        m.set_mem_worker_open_hook([hold_gate, pass3_gate, hook_calls] {
            const int n = hook_calls->fetch_add(1, std::memory_order_acq_rel) + 1;
            if (n == 1) hold_gate->arrive_and_wait();
            else if (n == 3) pass3_gate->arrive_and_wait();
        });
        s_gate.clip = sfx_clip;
        m.play(s_gate);
        check(hold_gate->wait_hit(), "mem_worker low fills: froze mem_worker_ inside open hook");

        std::vector<float> out(512 * 2);
        // Drain s_long (512/block) into low() (< 11,025) while s_short (256/block) drops into wants_fill()
        // (<= 9,000) yet remains healthy (>= 6,000) with fewer raw frames than s_long.
        for (int i = 0; i < 40 && !s_long.stream->low(); ++i) {
            m.render(out.data(), 512);
            m.collect();
        }

        const size_t long_avail_before = s_long.stream->available();
        const size_t short_avail_before = s_short.stream->available();
        check(s_long.stream->low() && !s_long.stream->virtual_paused.load() &&
                  !s_short.stream->low() && !s_short.stream->virtual_paused.load() &&
                  s_short.stream->wants_fill() && short_avail_before < long_avail_before,
              "mem_worker low fills: setup s_long low (%llu) > s_short healthy+wants_fill (%llu)",
              (unsigned long long)long_avail_before, (unsigned long long)short_avail_before);

        constexpr int kBurstOpens = 6;
        std::vector<Source> burst(kBurstOpens);
        for (int i = 0; i < kBurstOpens; ++i) {
            burst[size_t(i)].clip = sfx_clip;
            m.play(burst[size_t(i)]);
        }

        // Release Pass 1 (opens s_gate); Pass 2 runs Priority-1 low_fills (s_long) + Priority-2 opening (2 of 6)
        // and skips Priority-4 healthy_fills (s_short); Pass 3 freezes inside pass3_gate for inspection.
        hold_gate->release();
        check(pass3_gate->wait_hit(), "mem_worker low fills: froze mem_worker_ at start of Pass 3");

        const size_t long_avail_after = s_long.stream->available();
        const size_t short_avail_after = s_short.stream->available();
        int burst_opened = 0;
        for (const auto& bs : burst)
            if (bs.stream && bs.stream->opened()) burst_opened++;
        check(long_avail_after > long_avail_before && burst_opened == 2 &&
                  short_avail_after == short_avail_before && m.stats().underruns.load() == 0,
              "mem_worker low fills: Priority-1 topped up s_long (%llu->%llu) ahead of burst (%d/%d opened) and "
              "skipped healthy s_short (%llu->%llu), 0 underruns",
              (unsigned long long)long_avail_before, (unsigned long long)long_avail_after,
              burst_opened, kBurstOpens, (unsigned long long)short_avail_before,
              (unsigned long long)short_avail_after);

        pass3_gate->release();
        m.set_mem_worker_open_hook(nullptr);
        check(wait_for([&] {
                  for (const auto& bs : burst)
                      if (!bs.stream || !bs.stream->opened()) return false;
                  return s_short.stream->available() > short_avail_before;
              }),
              "mem_worker low fills: remaining burst opens and healthy s_short fill completed after release");
        for (int i = 0; i < 4; ++i) {
            m.render(out.data(), 512);
            m.collect();
        }
        check(m.stats().underruns.load() == 0,
              "mem_worker low fills: 0 underruns across live playback (%llu)",
              (unsigned long long)m.stats().underruns.load());

        for (auto& bs : burst) m.stop(bs);
        m.stop(s_gate);
        m.stop(s_short);
        m.stop(s_long);
        m.stop_workers();
    }

    // 2. Queued prewarm promotion on MemWorker must set mem_open_pending_ before waking mem_worker_.
    auto prewarm_clip =
        ClipAudio::load("mem_queued_prewarm", std::make_shared<MemoryBytes>(short_vbank), LoadType::Streaming, &err);
    auto gate_clip =
        ClipAudio::load("mem_gate_clip", std::make_shared<MemoryBytes>(short_vbank), LoadType::CompressedInMemory, &err);
    check(prewarm_clip && gate_clip && prewarm_clip->fully_cached(),
          "mem_worker prewarm claim: created fully-cached streaming clip");
    if (prewarm_clip && gate_clip) {
        auto hook_gate = std::make_shared<TestGate>();
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.block = 512;
        cfg.frame_driven = false;
        cfg.memory_buffer_ms = 500;
        Mixer m(cfg);

        m.set_mem_worker_open_hook([hook_gate] { hook_gate->arrive_and_wait(); });

        Source s_gate;
        s_gate.clip = gate_clip;
        m.play(s_gate);
        check(hook_gate->wait_hit(),
              "mem_worker prewarm claim: gated mem_worker_ inside open hook (mem_open_pending_ cleared)");
        check(!m.mem_open_pending_for_test(),
              "mem_worker prewarm claim: mem_open_pending_ is false while mem_worker_ is in open hook");

        // Prewarm stays Queued while mem_worker_ is held in hook; Play() claims it (Queued -> Live)
        // and MUST assert mem_open_pending_ = true.
        check(m.prewarm_stream(prewarm_clip), "mem_worker prewarm claim: prewarm_stream queued clip");
        check(!m.mem_open_pending_for_test(),
              "mem_worker prewarm claim: background prewarm does not set mem_open_pending_");
        Source s_claim;
        s_claim.clip = prewarm_clip;
        m.play(s_claim);
        const bool pending_set = m.mem_open_pending_for_test();
        hook_gate->release();
        m.set_mem_worker_open_hook(nullptr);

        check(pending_set,
              "mem_worker prewarm claim: claiming Queued MemWorker prewarm sets mem_open_pending_=true");
        check(wait_for([&] { return s_claim.stream && s_claim.stream->opened(); }),
              "mem_worker prewarm claim: claimed stream opened promptly after hook release");
        m.stop(s_gate);
        m.stop(s_claim);
        m.stop_workers();
    }
}

void test_reseek_slot_reservation_and_mem_worker_priority() {
    std::printf("Virtual-to-real reseek slot reservation & mem_worker priority order:\n");
    constexpr int kRate = 44100;
    constexpr int kBlock = 1024;
    const std::vector<uint8_t> vbank = make_vorbis_sine_bank(kRate * 3, 440.0, 0.35f);
    std::string err;
    auto clip = ClipAudio::load("reseek_storm_vorbis", std::make_shared<MemoryBytes>(vbank),
                                LoadType::CompressedInMemory, &err);
    check(clip != nullptr, "reseek storm: loaded CompressedInMemory Vorbis clip");
    if (!clip) return;

    // 1. Slot-vacation cascade prevention:
    //    4 real slots occupied by 4 priority-0 voices + 10 virtual priority-128 voices.
    //    When 1 real voice stops and only 1 real slot opens up, ONLY 1 virtual voice may enter
    //    needs_reseek() — it must keep its real slot across blocks instead of vacating it and
    //    cascading the other 9 virtual voices into needs_reseek() simultaneously.
    {
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.real_voices = 4;
        cfg.virtual_voices = 32;
        cfg.memory_buffer_ms = 500;
        cfg.frame_driven = false;
        Mixer m(cfg);

        std::vector<Source> reals(4), virts(10);
        for (int i = 0; i < 4; ++i) {
            reals[i].clip = clip;
            reals[i].priority = 0;
            reals[i].loop = true;
            m.play(reals[i]);
        }
        for (int i = 0; i < 10; ++i) {
            virts[i].clip = clip;
            virts[i].priority = 128;
            virts[i].volume = 0.9f - 0.05f * float(i);  // distinct audibilities so virts[0] ranks first
            virts[i].loop = true;
            m.play(virts[i]);
        }
        check(wait_for([&] {
                  for (const auto& s : reals)
                      if (!s.stream || !s.stream->opened() || s.stream->available() < 4096) return false;
                  for (const auto& s : virts)
                      if (!s.stream || !s.stream->opened()) return false;
                  return true;
              }),
              "reseek storm: all 4 real + 10 virtual streams opened");

        std::vector<float> out(size_t(kBlock) * 2);
        for (int b = 0; b < 6; ++b) {
            wait_for([&] {
                for (const auto& s : reals)
                    if (s.stream->available() < size_t(kBlock)) return false;
                return true;
            });
            m.render(out.data(), kBlock);
            m.collect();
        }

        // Hold mem_worker_ inside its open hook by playing a dummy voice while stopping reals[3],
        // so virts[0] stays in kReseeking across 5 consecutive DSP blocks.
        auto hook_gate = std::make_shared<TestGate>();
        m.set_mem_worker_open_hook([hook_gate] { hook_gate->arrive_and_wait(); });
        Source gate_src;
        gate_src.clip = clip;
        gate_src.priority = 200;
        m.play(gate_src);
        check(hook_gate->wait_hit(), "reseek storm: mem_worker_ paused in hook");

        m.stop(reals[3]);  // frees 1 real slot -> virts[0] promotes and enters kReseeking
        int max_concurrent_reseeking = 0;
        for (int b = 0; b < 5; ++b) {
            m.render(out.data(), kBlock);
            int cur_reseeking = 0;
            for (const auto& s : virts)
                if (s.stream->needs_reseek()) cur_reseeking++;
            max_concurrent_reseeking = std::max(max_concurrent_reseeking, cur_reseeking);
        }
        check(max_concurrent_reseeking == 1 && virts[0].stream->needs_reseek(),
              "reseek storm: single freed slot keeps exactly 1 voice reseeking across 5 blocks (max=%d)",
              max_concurrent_reseeking);
        bool others_paused = true;
        for (int i = 1; i < 10; ++i) others_paused &= virts[i].stream->virtual_paused.load();
        check(others_paused, "reseek storm: remaining 9 virtual voices stayed virtual_paused without cascading");

        // Now release mem_worker_ and verify virts[0] finishes reseeking and plays with 0 underruns.
        hook_gate->release();
        m.set_mem_worker_open_hook(nullptr);
        check(wait_for([&] { return virts[0].stream->opened() && virts[0].stream->available() >= size_t(kBlock); }),
              "reseek storm: virts[0] completed reseek after worker release");
        for (int b = 0; b < 4; ++b) {
            wait_for([&] {
                for (int i = 0; i < 3; ++i)
                    if (reals[i].stream->available() < size_t(kBlock)) return false;
                return virts[0].stream->available() >= size_t(kBlock);
            });
            m.render(out.data(), kBlock);
            m.collect();
        }
        check(m.stats().underruns.load() == 0,
              "reseek storm: 0 underruns across active real voices and promoted voice (%llu)",
              (unsigned long long)m.stats().underruns.load());

        for (auto& s : reals) m.stop(s);
        for (auto& s : virts) m.stop(s);
        m.stop(gate_src);
        m.stop_workers();
    }

    // 2. Simultaneous mass promotion + new SFX open:
    //    Stopping all 4 real voices promotes 4 virtual voices at once, capped to kMaxConcurrentReseeks (2),
    //    while a newly played priority-0 SFX opens promptly ahead of queued reseeks with 0 underruns.
    {
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.real_voices = 4;
        cfg.virtual_voices = 32;
        cfg.memory_buffer_ms = 500;
        cfg.frame_driven = false;
        Mixer m(cfg);

        std::vector<Source> reals(4), virts(6);
        for (int i = 0; i < 4; ++i) {
            reals[i].clip = clip;
            reals[i].priority = 0;
            reals[i].loop = true;
            m.play(reals[i]);
        }
        for (int i = 0; i < 6; ++i) {
            virts[i].clip = clip;
            virts[i].priority = 128;
            virts[i].loop = true;
            m.play(virts[i]);
        }
        check(wait_for([&] {
                  for (const auto& s : reals)
                      if (!s.stream || !s.stream->opened()) return false;
                  for (const auto& s : virts)
                      if (!s.stream || !s.stream->opened()) return false;
                  return true;
              }),
              "mass promotion: initial streams opened");

        std::vector<float> out(size_t(kBlock) * 2);
        for (int b = 0; b < 4; ++b) {
            m.render(out.data(), kBlock);
            m.collect();
        }

        // Hold mem_worker_ while stopping all 4 real voices simultaneously.
        auto hook_gate = std::make_shared<TestGate>();
        m.set_mem_worker_open_hook([hook_gate] { hook_gate->arrive_and_wait(); });
        Source gate_src;
        gate_src.clip = clip;
        gate_src.priority = 200;
        m.play(gate_src);
        check(hook_gate->wait_hit(), "mass promotion: mem_worker_ paused in hook");

        for (auto& s : reals) m.stop(s);
        m.render(out.data(), kBlock);
        int concurrent_reseeking = 0;
        for (const auto& s : virts)
            if (s.stream->needs_reseek()) concurrent_reseeking++;
        check(concurrent_reseeking <= 2,
              "mass promotion: concurrent reseeks capped at <= 2 (got %d)", concurrent_reseeking);

        // Fire a new priority-0 SFX while reseeks are queued, release hook, verify it opens promptly!
        Source death_sfx;
        death_sfx.clip = clip;
        death_sfx.priority = 0;
        death_sfx.loop = false;
        m.play(death_sfx);
        hook_gate->release();
        m.set_mem_worker_open_hook(nullptr);
        check(wait_for([&] { return death_sfx.stream && death_sfx.stream->opened(); }),
              "mass promotion: newly played priority-0 SFX opened promptly ahead of reseeks");
        for (int b = 0; b < 6; ++b) {
            wait_for([&] {
                if (death_sfx.stream->available() < size_t(kBlock) && !death_sfx.stream->producer_done()) return false;
                for (const auto& s : virts) {
                    if (s.stream && s.stream->opened() && !s.stream->virtual_paused.load() &&
                        s.stream->available() < size_t(kBlock) && !s.stream->producer_done())
                        return false;
                }
                return true;
            });
            m.render(out.data(), kBlock);
            m.collect();
        }
        check(m.stats().underruns.load() == 0,
              "mass promotion: 0 underruns during mass promotion + new SFX open (%llu)",
              (unsigned long long)m.stats().underruns.load());

        for (auto& s : virts) m.stop(s);
        m.stop(gate_src);
        m.stop(death_sfx);
        m.stop_workers();
    }
}

void test_fast_open_mixer_decodable_while_mem_worker_busy() {
    std::printf("Fast-open ready mixer_decodable clips while mem_worker is blocked/busy:\n");
    constexpr int kRate = 44100;
    constexpr int kBlock = 1024;
    const std::vector<uint8_t> vbank = make_vorbis_sine_bank(kRate * 2, 330.0, 0.35f);
    std::string err;
    auto busy_vorbis =
        ClipAudio::load("fast_open_busy_vorbis", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
    auto decoded_vorbis =
        ClipAudio::load("fast_open_decoded_vorbis", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
    auto pcm_clip = ramp_clip("fast_open_pcm", 8192, kRate, 100);
    check(busy_vorbis && decoded_vorbis && pcm_clip, "fast-open: created test clips");
    if (!busy_vorbis || !decoded_vorbis || !pcm_clip) return;

    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    ClipAudio::set_decode_cache(8 * 1024 * 1024, 5.0);
    decoded_vorbis->count_play();
    decoded_vorbis->note_play();
    check(decoded_vorbis->claim_decode() && decoded_vorbis->decode_once() && decoded_vorbis->decoded() &&
              decoded_vorbis->mixer_decodable(),
          "fast-open: decoded-once Vorbis clip is ready and mixer_decodable");

    MixerConfig cfg;
    cfg.rate = kRate;
    cfg.block = kBlock;
    cfg.frame_driven = false;
    cfg.memory_buffer_ms = 500;
    Mixer m(cfg);

    auto mem_gate = std::make_shared<TestGate>();
    m.set_mem_worker_open_hook([mem_gate] { mem_gate->arrive_and_wait(); });

    // Gate mem_worker_ inside its open hook with a compressed Vorbis voice so it cannot process anything.
    Source s_gate;
    s_gate.clip = busy_vorbis;
    m.play(s_gate);
    check(mem_gate->wait_hit(), "fast-open: mem_worker_ is deterministically held busy");

    // While mem_worker_ is completely blocked, play both the ready PCM clip and the decoded-once Vorbis clip.
    Source s_pcm, s_dec;
    s_pcm.clip = pcm_clip;
    s_dec.clip = decoded_vorbis;
    m.play(s_pcm);
    m.play(s_dec);
    const bool pcm_instant = s_pcm.stream && s_pcm.stream->opened() && !s_pcm.stream->streamer_filled();
    const bool dec_instant = s_dec.stream && s_dec.stream->opened() && !s_dec.stream->streamer_filled();
    const bool gate_still_waiting = s_gate.stream && !s_gate.stream->opened();

    // Render 4 blocks while mem_worker_ is STILL blocked: both fast-opened clips must sound with 0 delay!
    std::vector<float> out(size_t(kBlock) * 2);
    float peak = 0.0f;
    for (int b = 0; b < 4; ++b) {
        m.render(out.data(), kBlock);
        for (float v : out) peak = std::max(peak, std::fabs(v));
        m.collect();
    }
    int starts = 0;
    int64_t delay_max = -1;
    m.take_starts(starts, delay_max);
    check(pcm_instant && dec_instant && gate_still_waiting && starts == 2 && delay_max == 0 && peak > 0.01f &&
              m.stats().underruns.load() == 0,
          "fast-open: ready PCM (%d) and decoded-once (%d) opened immediately with 0-frame delay (starts=%d, "
          "delay=%lld, peak=%.3f, underruns=%llu) while mem_worker blocked (%d)",
          int(pcm_instant), int(dec_instant), starts, (long long)delay_max, double(peak),
          (unsigned long long)m.stats().underruns.load(), int(gate_still_waiting));

    mem_gate->release();
    m.set_mem_worker_open_hook(nullptr);
    m.stop(s_gate);
    m.stop(s_pcm);
    m.stop(s_dec);
    m.stop_workers();
    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    ClipAudio::set_decode_cache(0, 3.0);
}

void test_pending_burst_decode_once_and_live_stream_upgrade() {
    std::printf("Pending PlayOnAwake burst triggers decode_once & live Vorbis streams upgrade to PCM:\n");
    constexpr int kRate = 44100;
    constexpr int kBlock = 1024;
    const std::vector<uint8_t> vbank = make_vorbis_sine_bank(kRate / 2, 440.0, 0.35f);  // 0.5 s stereo Vorbis

    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    ClipAudio::set_decode_cache(8 * 1024 * 1024, 5.0);

    // 1. A single Pending play (plays == 1) must NOT trigger decode_once after clip->read().
    {
        auto gated = std::make_shared<GatedBytes>(vbank);
        auto single_clip = ClipAudio::deferred(
            "pending_single_vorbis", LoadType::CompressedInMemory, 2, kRate, kRate / 2,
            [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; }, Codec::Vorbis);
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = false;
        cfg.memory_buffer_ms = 250;
        Mixer m(cfg);
        Source s;
        s.clip = single_clip;
        m.play(s);
        check(single_clip->state() == ClipAudio::State::Pending && single_clip->plays_since_evict() == 1,
              "pending single: queued while Pending with 1 play");
        gated->open_all = true;
        check(wait_for([&] { return single_clip->ready() && s.stream && s.stream->opened(); }),
              "pending single: clip read and stream opened");
        // Enqueue a sentinel urgent load so we deterministically know loader_main finished the post-read path.
        BankSpec sent_spec;
        sent_spec.samples = 128;
        const std::vector<uint8_t> sent_bank = make_bank(sent_spec);
        auto sentinel = ClipAudio::deferred(
            "pending_single_sentinel", LoadType::CompressedInMemory, 2, kRate, sent_spec.samples,
            [sent_bank](std::string*, double*) -> std::shared_ptr<Bytes> {
                return std::make_shared<MemoryBytes>(sent_bank);
            });
        m.load_clip(sentinel, Mixer::LoadPriority::Urgent);
        check(wait_for([&] { return sentinel->ready(); }), "pending single: loader completed post-read pass");
        check(!single_clip->decoded() && !single_clip->decode_claimed(),
              "pending single: single play while Pending does NOT trigger decode_once");
        m.stop(s);
        m.stop_workers();
    }

    // 2. Burst of 4 Pending plays triggers decode_once immediately after clip->read(); hold decode_once
    //    mid-job so all 4 live streams open as Vorbis first, then release decode_once and verify all 4
    //    live streams seamlessly upgrade to decoded PCM and Vorbis decode_tally stops growing!
    {
        auto gated = std::make_shared<GatedBytes>(vbank);
        auto burst_clip = ClipAudio::deferred(
            "pending_burst_vorbis", LoadType::CompressedInMemory, 2, kRate, kRate / 2,
            [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; }, Codec::Vorbis);
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = false;
        cfg.memory_buffer_ms = 250;
        Mixer m(cfg);

        auto decode_gate = std::make_shared<TestGate>();
        m.set_loader_decode_step_hook([decode_gate](bool done) {
            if (!done) decode_gate->arrive_and_wait();
        });

        constexpr int kBurst = 3;
        std::vector<Source> sources(kBurst);
        for (int i = 0; i < kBurst; ++i) {
            sources[size_t(i)].clip = burst_clip;
            sources[size_t(i)].loop = true;
            m.play(sources[size_t(i)]);
        }
        check(burst_clip->state() == ClipAudio::State::Pending && burst_clip->plays_since_evict() == kBurst,
              "pending burst: %d voices queued while Pending (plays=%u)", kBurst, burst_clip->plays_since_evict());

        // Release disk gate: loader reads clip and immediately starts decode_once (pausing at step 1),
        // while mem_worker opens all 4 live streams as Vorbis (!mixer_decodable_snapshot()).
        gated->open_all = true;
        const bool decode_paused_ok = decode_gate->wait_hit();
        check(decode_paused_ok && wait_for([&] {
                  if (!burst_clip->ready()) return false;
                  for (const auto& s : sources)
                      if (!s.stream || !s.stream->opened()) return false;
                  return true;
              }),
              "pending burst: post-read decode_once started automatically and all %d streams opened as Vorbis", kBurst);

        int vorbis_live = 0;
        for (const auto& s : sources)
            if (s.stream && s.stream->streamer_filled() && !s.stream->decoded_upgraded()) vorbis_live++;
        check(vorbis_live == kBurst, "pending burst: all %d live streams started as Vorbis (%d)", kBurst, vorbis_live);

        // Render blocks while still Vorbis until mem_worker refills and advances decode_tally.
        std::vector<float> out(size_t(kBlock) * 2);
        const uint64_t tally_before_vorbis = decode_tally().frames.load(std::memory_order_relaxed);
        for (int b = 0; b < 32 && decode_tally().frames.load(std::memory_order_relaxed) == tally_before_vorbis; ++b) {
            wait_for([&] {
                for (const auto& s : sources)
                    if (s.stream->available() < size_t(kBlock)) return false;
                return true;
            });
            m.render(out.data(), kBlock);
            m.collect();
            if (b >= 4) {
                // Give mem_worker a chance to observe wants_fill() once the ring drops below 75%.
                wait_for([&] {
                    if (decode_tally().frames.load(std::memory_order_relaxed) > tally_before_vorbis) return true;
                    for (const auto& s : sources)
                        if (s.stream->wants_fill()) return false;
                    return true;
                });
            }
        }
        const uint64_t tally_after_vorbis = decode_tally().frames.load(std::memory_order_relaxed);
        check(tally_after_vorbis > tally_before_vorbis,
              "live upgrade: Vorbis decode tally grew before decode_once completed (%llu -> %llu us)",
              (unsigned long long)tally_before_vorbis, (unsigned long long)tally_after_vorbis);

        // Now release decode_once so burst_clip->decoded() publishes, and keep rendering so mem_worker refills
        // every live stream and upgrades each one to ScaledPcm16Decoder seamlessly!
        decode_gate->release();
        m.set_loader_decode_step_hook(nullptr);
        check(wait_for([&] { return burst_clip->decoded(); }),
              "pending burst: decode_once published decoded PCM");

        const bool all_upgraded = wait_for([&] {
            bool all_ready = true;
            for (const auto& s : sources)
                if (!s.stream || s.stream->available() < size_t(kBlock) * 2) all_ready = false;
            if (all_ready) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            for (const auto& s : sources)
                if (!s.stream || !s.stream->decoded_upgraded()) return false;
            return true;
        });
        check(all_upgraded, "live upgrade: all %d live Vorbis streams upgraded in place to decoded PCM", kBurst);

        // Once all live streams are upgraded, render > 1 full loop (24 blocks = ~0.55 s > 0.5 s clip):
        // Vorbis decode_tally MUST stop growing completely while audio keeps playing cleanly!
        const uint64_t tally_after_upgrade = decode_tally().frames.load(std::memory_order_relaxed);
        float peak_after_upgrade = 0.0f;
        for (int b = 0; b < 24; ++b) {
            wait_for([&] {
                for (const auto& s : sources)
                    if (s.stream->available() < size_t(kBlock)) return false;
                return true;
            });
            m.render(out.data(), kBlock);
            for (float v : out) peak_after_upgrade = std::max(peak_after_upgrade, std::fabs(v));
            m.collect();
        }
        const uint64_t tally_final = decode_tally().frames.load(std::memory_order_relaxed);
        check(tally_final == tally_after_upgrade && peak_after_upgrade > 0.1f && m.stats().underruns.load() == 0,
              "live upgrade: Vorbis decode tally stopped growing after upgrade (%llu == %llu us), audio active "
              "(peak=%.3f), 0 underruns (%llu)",
              (unsigned long long)tally_after_upgrade, (unsigned long long)tally_final, double(peak_after_upgrade),
              (unsigned long long)m.stats().underruns.load());

        for (auto& s : sources) m.stop(s);
        m.stop_workers();
    }

    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    ClipAudio::set_decode_cache(0, 3.0);
}

void test_skip_zero_and_underrun_fast_path() {
    std::printf("Stream::skip(0) & empty-ring O(1) underrun fast-path cursor/underrun accounting:\n");
    // 1. Direct Stream::skip(0) and skip(N) / read(0) / read(N) on an empty ring.
    {
        auto clip = ramp_clip("skip_zero_clip", 4096, 44100, 1);
        auto dec = clip->open(0);
        Stream st(clip, std::move(dec), 4096, false, true);
        float buf[16] = {};
        check(st.available() == 0 && st.skip(0) == 0 && st.skip(100) == 0 && st.read(buf, 0) == 0 &&
                  st.read(buf, 8) == 0 && st.available() == 0,
              "skip(0)/empty ring: skip and read return 0 cleanly without moving cursor");
        st.fill(100);
        check(st.available() == 100 && st.skip(0) == 0 && st.available() == 100 && st.skip(40) == 40 &&
                  st.available() == 60,
              "skip(0)/non-empty ring: skip(0) is a no-op and skip(40) advances exactly 40 frames");
    }

    // 2. Looping stream underrun across multiple dry blocks with non-1.0 pitch: O(1) fast-path keeps
    //    exact DSP-locked cursor across wraps and resumes bit-exact once data arrives again.
    {
        constexpr int kRate = 44100;
        constexpr int kBlock = 1024;
        BankSpec spec;
        spec.samples = 10000;
        std::vector<int16_t> pcm;
        auto gated = std::make_shared<GatedBytes>(make_bank(spec, &pcm));
        gated->allowed = 0x3c + 8 + 4096 * 4;  // header + 4096 frames prefill
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);
        auto clip = ClipAudio::load("underrun_loop_fast", gated, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);

        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = false;
        Mixer m(cfg);

        Source s;
        s.clip = clip;
        s.loop = true;
        s.pitch = 1.5f;  // 1536 clip frames per 1024-sample block: wraps clip multiple times while dry!
        m.play(s);
        check(wait_for([&] { return s.stream && s.stream->opened() && s.stream->available() >= 4096; }),
              "underrun fast-path (loop): opened with 4096 prefill");

        std::vector<float> out(size_t(kBlock) * 2);
        // 20 blocks * 1024 * 1.5 = 30,720 clip frames (3+ full wraps of the 10,000-frame clip while dry!).
        bool dry_blocks_silent = true;
        for (int b = 0; b < 20; ++b) {
            m.render(out.data(), kBlock);
            m.collect();
            if (b >= 4) {  // after prefill (4096 / 1536 = 2.67 blocks) is completely exhausted
                for (float v : out)
                    if (v != 0.0f) dry_blocks_silent = false;
            }
        }
        const uint64_t underruns_dry = m.stats().underruns.load();
        const int64_t expected_pos = (20 * int64_t(kBlock) * 3 / 2) % spec.samples;  // 30720 % 10000 = 720
        const int64_t actual_pos = m.position(s);
        check(dry_blocks_silent && underruns_dry >= 16 && actual_pos == expected_pos,
              "underrun fast-path (loop): dry blocks silent (%d), underruns=%llu, exact wrapped cursor %lld == %lld",
              int(dry_blocks_silent), (unsigned long long)underruns_dry, (long long)actual_pos,
              (long long)expected_pos);

        // Release disk gate and verify stream catches up past all missing frames and resumes sounding!
        gated->open_all = true;
        float resumed_peak = 0.0f;
        for (int b = 0; b < 40; ++b) {
            wait_for([&] { return s.stream->available() >= 2048; });
            m.render(out.data(), kBlock);
            if (b >= 30) {
                for (float v : out) resumed_peak = std::max(resumed_peak, std::fabs(v));
            }
            m.collect();
        }
        check(resumed_peak > 0.01f && m.is_playing(s),
              "underrun fast-path (loop): resumes sounding cleanly after disk catches up (peak=%.3f)",
              double(resumed_peak));
        m.stop(s);
        m.stop_workers();
    }

    // 3. Non-looping stream that runs dry past EOF finishes cleanly at exact clip end via fast-path.
    {
        constexpr int kRate = 44100;
        constexpr int kBlock = 1024;
        BankSpec spec;
        spec.samples = 10000;
        auto gated = std::make_shared<GatedBytes>(make_bank(spec));
        gated->allowed = 0x3c + 8 + 4096 * 4;
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);
        auto clip = ClipAudio::load("underrun_oneshot_fast", gated, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);

        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = false;
        Mixer m(cfg);

        Source s;
        s.clip = clip;
        s.loop = false;
        m.play(s);
        check(wait_for([&] { return s.stream && s.stream->opened() && s.stream->available() >= 4096; }),
              "underrun fast-path (non-loop): opened with 4096 prefill");

        std::vector<float> out(size_t(kBlock) * 2);
        // 9 blocks = 9216 < 10000: still playing (starved). 10th block = 10240 >= 10000: finishes!
        for (int b = 0; b < 9; ++b) {
            m.render(out.data(), kBlock);
            m.collect();
        }
        const bool alive_at_9 = m.is_playing(s);
        const int64_t pos_at_9 = m.position(s);
        m.render(out.data(), kBlock);
        m.collect();
        const bool ended_at_10 = !m.is_playing(s);
        check(alive_at_9 && pos_at_9 == 9 * kBlock && ended_at_10 && m.stats().underruns.load() >= 5,
              "underrun fast-path (non-loop): exact cursor at block 9 (%lld == %d) and finishes on block 10 (alive=%d, "
              "ended=%d, underruns=%llu)",
              (long long)pos_at_9, 9 * kBlock, int(alive_at_9), int(ended_at_10),
              (unsigned long long)m.stats().underruns.load());
        gated->open_all = true;
        m.stop_workers();
    }
}

void test_vita_core2_underrun_and_start_silent_fixes() {
    std::printf("PlayScheduled volume==0 prefill, start_silent->audible decode_once, prefill_skipped priority & loader backoff:\n");
    constexpr int kRate = 48000;
    constexpr int kBlock = 1024;
    const std::vector<uint8_t> vbank = make_vorbis_sine_bank(kRate, 440.0, 0.35f);

    // 1. PlayScheduled(at > now) with volume == 0 (fade-in / AHDSR Attack) must NOT skip prefill,
    //    must start cleanly with 0 reseek stall and 0 underruns when volume ramps > 0, and must still
    //    promote into decode_once on repeat plays; explicit mute==true still skips prefill.
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(8 * 1024 * 1024, 5.0);
        std::string err;
        auto clip = ClipAudio::load("sched_fadein_vorbis", std::make_shared<MemoryBytes>(vbank),
                                    LoadType::CompressedInMemory, &err);
        auto muted_clip = ClipAudio::load("sched_muted_vorbis", std::make_shared<MemoryBytes>(vbank),
                                          LoadType::CompressedInMemory, &err);
        check(clip && muted_clip, "sched fade-in: loaded Vorbis clips");
        if (clip && muted_clip) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.frame_driven = false;
            cfg.memory_buffer_ms = 500;
            Mixer m(cfg);
            std::vector<float> out(size_t(kBlock) * 2);

            Source s;
            s.clip = clip;
            s.volume = 0.0f;  // fade-in starts at 0
            const double start_dsp = double(kBlock * 4) / double(kRate);
            m.play(s, Mixer::When::AtDsp, start_dsp);
            check(wait_for([&] { return s.stream && s.stream->opened(); }),
                  "sched fade-in: PlayScheduled(at > now, vol=0) opened during lookahead");
            check(!s.stream->skip_prefill.load() && !s.stream->prefill_skipped() &&
                      s.stream->available() >= size_t(kBlock) * 4 && s.stream->capacity() > size_t(kBlock),
                  "sched fade-in: PlayScheduled(at > now, vol=0) prefilled full ring (avail=%llu cap=%llu)",
                  (unsigned long long)s.stream->available(), (unsigned long long)s.stream->capacity());

            // Advance 4 blocks to the scheduled start while still volume == 0, then 1 block after
            // scheduled start raise volume > 0 (simulating AHDSR Attack ramp one frame after dsp).
            for (int b = 0; b < 5; ++b) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            s.volume = 1.0f;
            m.update_params(s);
            m.render(out.data(), kBlock);
            m.collect();
            float peak = 0.0f;
            for (float v : out) peak = std::max(peak, std::fabs(v));
            check(!s.stream->needs_reseek() && peak > 0.05f && m.stats().underruns.load() == 0,
                  "sched fade-in: audible immediately after volume ramp with no reseek stall (peak=%.3f underruns=%llu)",
                  double(peak), (unsigned long long)m.stats().underruns.load());

            // 2nd PlayScheduled at volume == 0 triggers decode_once promotion automatically!
            Source s2;
            s2.clip = clip;
            s2.volume = 0.0f;
            m.play(s2, Mixer::When::AtDsp, m.dsp_time() + double(kBlock * 4) / double(kRate));
            check(wait_for([&] { return clip->decoded(); }),
                  "sched fade-in: repeated PlayScheduled(vol=0) promotes clip to decode_once");

            // Explicit mute == true on PlayScheduled STILL skips prefill.
            Source sm;
            sm.clip = muted_clip;
            sm.mute = true;
            m.play(sm, Mixer::When::AtDsp, m.dsp_time() + double(kBlock * 4) / double(kRate));
            check(wait_for([&] { return sm.stream && sm.stream->opened(); }),
                  "sched muted: stream opened");
            check(sm.stream->prefill_skipped() && sm.stream->available() == 0,
                  "sched muted: explicit mute==true still skips prefill (avail=%llu)",
                  (unsigned long long)sm.stream->available());

            m.stop(s);
            m.stop(s2);
            m.stop(sm);
            m.stop_workers();
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(0, 3.0);
    }

    // 2. Non-scheduled start_silent (volume == 0) -> update_params(volume > 0) counts play exactly once,
    //    promotes to decode_once on repeat, sets mem_open_pending_ when clearing skip_prefill on an
    //    unsettled stream, and wakes prefill_skipped() streams ahead of kMaxConcurrentReseeks = 2.
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(8 * 1024 * 1024, 5.0);
        std::string err;
        auto clip = ClipAudio::load("start_silent_promo_vorbis", std::make_shared<MemoryBytes>(vbank),
                                    LoadType::CompressedInMemory, &err);
        check(clip != nullptr, "start_silent promo: loaded Vorbis clip");
        if (clip) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.real_voices = 8;
            cfg.virtual_voices = 16;
            cfg.frame_driven = false;
            cfg.memory_buffer_ms = 500;
            Mixer m(cfg);
            std::vector<float> out(size_t(kBlock) * 2);

            // Play #1 at volume == 0: not counted while silent; counted ONCE on first audible update_params().
            Source s1;
            s1.clip = clip;
            s1.volume = 0.0f;
            m.play(s1);
            check(clip->plays_since_evict() == 0 && !clip->decoded(),
                  "start_silent promo: silent play does not count before becoming audible (plays=%u)",
                  clip->plays_since_evict());
            s1.volume = 0.25f;
            m.update_params(s1);
            s1.volume = 0.6f;
            m.update_params(s1);
            s1.volume = 1.0f;
            m.update_params(s1);
            check(clip->plays_since_evict() == 1 && !clip->decoded(),
                  "start_silent promo: multiple audible update_params count play #1 exactly once (plays=%u)",
                  clip->plays_since_evict());

            // Play #2 at volume == 0 -> update_params(volume > 0) counts play #2 once AND triggers decode_once!
            Source s2;
            s2.clip = clip;
            s2.volume = 0.0f;
            m.play(s2);
            check(clip->plays_since_evict() == 1,
                  "start_silent promo: play #2 stays at plays=1 while still silent");
            s2.volume = 0.5f;
            m.update_params(s2);
            s2.volume = 1.0f;
            m.update_params(s2);
            check(clip->plays_since_evict() == 2,
                  "start_silent promo: play #2 counted once on audible transition (plays=%u)",
                  clip->plays_since_evict());
            check(wait_for([&] { return clip->decoded(); }),
                  "start_silent promo: start_silent -> update_params(vol>0) triggered decode_once promotion");

            m.stop(s1);
            m.stop(s2);

            // Verify clearing skip_prefill on an unsettled stream sets mem_open_pending_.
            auto clip2 = ClipAudio::load("start_silent_pending_flag", std::make_shared<MemoryBytes>(vbank),
                                         LoadType::CompressedInMemory, &err);
            auto pending_gate = std::make_shared<TestGate>();
            m.set_mem_worker_open_hook([pending_gate] { pending_gate->arrive_and_wait(); });
            Source sg;
            sg.clip = clip2;
            m.play(sg);
            check(pending_gate->wait_hit(), "start_silent pending: mem_worker held inside hook");
            Source sp;
            sp.clip = clip2;
            sp.volume = 0.0f;
            m.play(sp);
            m.set_mem_open_pending_for_test(false);
            sp.volume = 1.0f;
            m.update_params(sp);
            check(!sp.stream->skip_prefill.load() && m.mem_open_pending_for_test(),
                  "start_silent pending: update_params cleared skip_prefill and set mem_open_pending_");
            pending_gate->release();
            m.set_mem_worker_open_hook(nullptr);
            check(wait_for([&] { return sp.stream->opened() && sp.stream->available() >= size_t(kBlock) * 4; }),
                  "start_silent pending: unsettled stream opened directly with full prefill");
            m.stop(sg);
            m.stop(sp);

            // Verify 4 prefill_skipped() wakeups bypass kMaxConcurrentReseeks = 2 and complete cleanly.
            auto clip3 = ClipAudio::load("prefill_skipped_burst", std::make_shared<MemoryBytes>(vbank),
                                         LoadType::CompressedInMemory, &err);
            std::vector<Source> burst(4);
            for (auto& bs : burst) {
                bs.clip = clip3;
                bs.loop = true;
                bs.volume = 0.0f;
                m.play(bs);
            }
            check(wait_for([&] {
                      for (const auto& bs : burst)
                          if (!bs.stream || !bs.stream->opened() || !bs.stream->prefill_skipped()) return false;
                      return true;
                  }),
                  "prefill_skipped burst: all 4 silent streams opened with prefill_skipped=true");
            for (int b = 0; b < 2; ++b) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            // Hold mem_worker while waking all 4 simultaneously so we can observe all 4 enter kReseeking!
            auto burst_gate = std::make_shared<TestGate>();
            m.set_mem_worker_open_hook([burst_gate] { burst_gate->arrive_and_wait(); });
            Source hold_src;
            hold_src.clip = clip3;
            m.play(hold_src);
            check(burst_gate->wait_hit(), "prefill_skipped burst: mem_worker held for simultaneous wakeup");
            for (auto& bs : burst) {
                bs.volume = 1.0f;
                m.update_params(bs);
            }
            m.render(out.data(), kBlock);
            m.collect();
            int reseeking_now = 0;
            for (const auto& bs : burst)
                if (bs.stream->needs_reseek()) reseeking_now++;
            check(reseeking_now == 4,
                  "prefill_skipped burst: all 4 first-audible wakeups bypassed kMaxConcurrentReseeks=2 (got %d)",
                  reseeking_now);
            burst_gate->release();
            m.set_mem_worker_open_hook(nullptr);
            check(wait_for([&] {
                      for (const auto& bs : burst)
                          if (!bs.stream->opened() || bs.stream->prefill_skipped() ||
                              bs.stream->available() < size_t(kBlock))
                              return false;
                      return true;
                  }),
                  "prefill_skipped burst: all 4 wakeups expanded and prefilled cleanly");
            for (auto& bs : burst) m.stop(bs);
            m.stop(hold_src);
            m.stop_workers();
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(0, 3.0);
    }

    // 3. loader_main() background decode_once backs off when mem_low_ / streams_low_ / mem_open_pending_ /
    //    open_pending_ is set, while still servicing urgent load_queue_ reads immediately!
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(8 * 1024 * 1024, 5.0);
        std::string err;
        auto decode_clip = ClipAudio::load("loader_backoff_vorbis", std::make_shared<MemoryBytes>(vbank),
                                           LoadType::CompressedInMemory, &err);
        BankSpec spec;
        spec.samples = 4096;
        const std::vector<uint8_t> urgent_bank = make_bank(spec);
        auto urgent_clip = ClipAudio::deferred(
            "loader_backoff_urgent", LoadType::CompressedInMemory, 2, 44100, spec.samples,
            [urgent_bank](std::string*, double*) -> std::shared_ptr<Bytes> {
                return std::make_shared<MemoryBytes>(urgent_bank);
            });
        check(decode_clip != nullptr, "loader backoff: loaded 1 s Vorbis clip");
        if (decode_clip) {
            auto park_clip = ClipAudio::load("loader_backoff_park_vorbis", std::make_shared<MemoryBytes>(vbank),
                                             LoadType::CompressedInMemory, &err);
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.frame_driven = false;
            cfg.worker_idle_ms = 500;
            Mixer m(cfg);

            auto steps = std::make_shared<std::atomic<int>>(0);
            auto step1_gate = std::make_shared<TestGate>();
            m.set_loader_decode_step_hook([steps, step1_gate](bool done) {
                steps->fetch_add(1, std::memory_order_relaxed);
                if (!done) step1_gate->arrive_and_wait();
            });

            // Trigger decode_once via 2 plays. Wait for both streams to finish opening/filling, then
            // deterministically park mem_worker_ inside mem_worker_open_hook (which runs AFTER
            // mem_open_pending_.store(false) and mem_low_.store(false)) so mem_worker_ cannot overwrite
            // our injected mem_low_ flag during the backoff check.
            Source s1, s2, s_park;
            s1.clip = decode_clip;
            s2.clip = decode_clip;
            m.play(s1);
            m.play(s2);
            check(step1_gate->wait_hit() && wait_for([&] {
                      return s1.stream && s1.stream->opened() && !s1.stream->wants_fill() &&
                             s2.stream && s2.stream->opened() && !s2.stream->wants_fill();
                  }),
                  "loader backoff: paused at step 1 after mem_worker finished opening streams");
            auto mem_park_gate = std::make_shared<TestGate>();
            m.set_mem_worker_open_hook([mem_park_gate] { mem_park_gate->arrive_and_wait(); });
            s_park.clip = park_clip;
            m.play(s_park);
            check(mem_park_gate->wait_hit(), "loader backoff: parked mem_worker_ deterministically");
            m.set_mem_low_for_test(true);
            step1_gate->release();
            const int steps_paused = steps->load(std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
            const int steps_after_wait = steps->load(std::memory_order_relaxed);
            check(steps_after_wait == steps_paused && !decode_clip->decoded(),
                  "loader backoff: decode_once backed off while mem_low_=true (steps %d -> %d)",
                  steps_paused, steps_after_wait);

            // While mem_low_ is STILL true, an urgent load_clip() must wake loader_main and finish immediately!
            const auto t0 = std::chrono::steady_clock::now();
            m.load_clip(urgent_clip, Mixer::LoadPriority::Urgent);
            const bool urgent_ready = wait_for([&] { return urgent_clip->ready(); });
            const auto urgent_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - t0)
                                       .count();
            const int steps_during_urgent = steps->load(std::memory_order_relaxed);
            check(urgent_ready && urgent_ms < 250 && steps_during_urgent == steps_paused,
                  "loader backoff: urgent load_queue_ serviced in %lld ms while decode_once stayed backed off "
                  "(steps=%d)",
                  (long long)urgent_ms, steps_during_urgent);

            // Also verify open_pending_ keeps decode_once backed off once mem_low_ clears.
            m.set_open_pending_for_test(true);
            m.set_mem_low_for_test(false);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
            const int steps_open_pending = steps->load(std::memory_order_relaxed);
            check(steps_open_pending == steps_paused && !decode_clip->decoded(),
                  "loader backoff: open_pending_=true also holds off background decode_once (steps=%d)",
                  steps_open_pending);

            // Clearing all busy flags lets decode_once resume and finish promptly!
            m.set_open_pending_for_test(false);
            check(wait_for([&] { return decode_clip->decoded(); }) && steps->load(std::memory_order_relaxed) > steps_paused,
                  "loader backoff: decode_once resumed and completed once workers_busy cleared (steps=%d)",
                  steps->load(std::memory_order_relaxed));

            mem_park_gate->release();
            m.set_mem_worker_open_hook(nullptr);
            m.set_loader_decode_step_hook(nullptr);
            m.stop(s_park);
            m.stop(s1);
            m.stop(s2);
            m.stop_workers();
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(0, 3.0);
    }
}


void test_bus_silent_stream_virtualization() {
    constexpr int kRate = 24000;
    constexpr int kBlock = 512;
    const std::vector<uint8_t> vbank = make_vorbis_sine_bank(kRate * 2, 440.0, 0.5f);
    std::string err;

    // 1. Pre-fader bus mute (gain=0): virtualizes Vorbis stream after hysteresis grace, stops ring drain,
    //    advances logical position accurately, and seeks to exact sample on unmute with click-free resumption.
    {
        auto clip = ClipAudio::load("bus_mute_vorbis", std::make_shared<MemoryBytes>(vbank),
                                    LoadType::CompressedInMemory, &err);
        check(clip != nullptr, "bus silent virt: loaded 2 s Vorbis clip");
        if (clip) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.frame_driven = false;
            cfg.memory_buffer_ms = 500;
            Mixer m(cfg);
            m.set_bus(1, 0, 1.0f, 1.0f);
            Source s;
            s.clip = clip;
            s.loop = true;
            s.bus_id = 1;
            m.play(s);
            check(wait_for([&] { return s.stream && s.stream->opened() && !s.stream->wants_fill(); }),
                  "bus silent virt: stream opened");
            std::vector<float> out(size_t(kBlock) * 2);
            float peak_before = 0.0f;
            for (int i = 0; i < 4; i++) {
                wait_for([&] { return s.stream->available() >= size_t(kBlock) * 2; });
                m.render(out.data(), kBlock);
                for (float v : out) peak_before = std::max(peak_before, std::fabs(v));
                m.collect();
            }
            check(peak_before > 0.1f, "bus silent virt: audible before bus mute (peak=%.3f)", peak_before);

            // Brief 2-block mute (< kSilentVirtualBlocks=4 grace) must NOT latch virtual_paused or reseek.
            m.set_bus(1, 0, 0.0f, 1.0f);
            for (int i = 0; i < 3; i++) {
                wait_for([&] { return s.stream->available() >= size_t(kBlock) * 2; });
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(!s.stream->virtual_paused.load(), "bus silent virt: brief mute stays unpaused during hysteresis grace");
            m.set_bus(1, 0, 1.0f, 1.0f);
            wait_for([&] { return s.stream->available() >= size_t(kBlock) * 2; });
            m.render(out.data(), kBlock);
            m.collect();
            check(!s.stream->needs_reseek() && !s.stream->virtual_paused.load(),
                  "bus silent virt: brief mute resumed without reseek");

            // Let mem_worker top up before muting so no in-flight fill completes after virtual_paused latches.
            wait_for([&] { return !s.stream->wants_fill(); });
            // Sustained bus mute: virtual_paused latches and ring stops draining while logical cursor advances.
            m.set_bus(1, 0, 0.0f, 1.0f);
            for (int i = 0; i < 8; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(s.stream->virtual_paused.load(), "bus silent virt: sustained bus mute latches virtual_paused");
            // Barrier with mem_worker_ so any fill() started before virtual_paused latched has completed.
            {
                Source probe;
                probe.clip = clip;
                probe.mute = true;
                m.play(probe);
                wait_for([&] { return probe.stream && probe.stream->opened(); });
                m.stop(probe);
            }
            const size_t avail_frozen = s.stream->available();
            const int64_t pos_before = m.position(s);
            constexpr int kSilentBlocks = 20;
            for (int i = 0; i < kSilentBlocks; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            const size_t avail_after = s.stream->available();
            const int64_t pos_after = m.position(s);
            const int64_t clip_len = clip->length();
            const int64_t advance_frames = int64_t(std::llround(double(kSilentBlocks) * kBlock * double(clip->rate()) / double(kRate)));
            const int64_t expected_pos = (pos_before + advance_frames) % clip_len;
            const int64_t pos_err = std::llabs(pos_after - expected_pos);
            check(avail_after == avail_frozen && pos_err <= 2,
                  "bus silent virt: ring frozen (%llu -> %llu) and logical cursor exact (pos=%lld exp=%lld)",
                  (unsigned long long)avail_frozen, (unsigned long long)avail_after, (long long)pos_after, (long long)expected_pos);

            // Unmute bus: triggers worker reseek to exact position and resumes audible with 0 underruns.
            m.set_bus(1, 0, 1.0f, 1.0f);
            m.render(out.data(), kBlock);
            m.collect();
            check(wait_for([&] { return s.stream->opened() && !s.stream->needs_reseek(); }),
                  "bus silent virt: worker completed reseek on bus unmute");
            float peak_after = 0.0f;
            for (int i = 0; i < 6; i++) {
                wait_for([&] { return s.stream->available() >= size_t(kBlock) * 2; });
                m.render(out.data(), kBlock);
                for (float v : out) peak_after = std::max(peak_after, std::fabs(v));
                m.collect();
            }
            check(peak_after > 0.1f && m.stats().underruns.load() == 0,
                  "bus silent virt: resumed audible on unmute (peak=%.3f underruns=%llu)",
                  peak_after, (unsigned long long)m.stats().underruns.load());
            m.stop(s);
            m.stop_workers();
        }
    }

    // 2. Ancestor bus post_gain==0 + looping wrap across >2 full clip lengths while silent + master==0 virtualization.
    {
        const std::vector<uint8_t> short_vbank = make_vorbis_sine_bank(kRate / 2, 440.0, 0.5f);  // 0.5 s clip
        auto clip = ClipAudio::load("bus_loop_wrap_vorbis", std::make_shared<MemoryBytes>(short_vbank),
                                    LoadType::CompressedInMemory, &err);
        check(clip != nullptr, "bus loop wrap: loaded 0.5 s Vorbis clip");
        if (clip) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.frame_driven = false;
            cfg.memory_buffer_ms = 500;
            Mixer m(cfg);
            m.set_bus(1, 0, 1.0f, 1.0f);  // parent bus
            m.set_bus(2, 1, 1.0f, 1.0f);  // child bus
            Source s;
            s.clip = clip;
            s.loop = true;
            s.bus_id = 2;
            m.play(s);
            check(wait_for([&] { return s.stream && s.stream->opened() && !s.stream->wants_fill(); }),
                  "bus loop wrap: opened");
            std::vector<float> out(size_t(kBlock) * 2);
            m.render(out.data(), kBlock);
            m.collect();

            // Silence parent bus via post_gain=0 (child has gain=1, post_gain=1).
            m.set_bus(1, 0, 1.0f, 0.0f);
            for (int i = 0; i < 8; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(s.stream->virtual_paused.load(), "bus loop wrap: child virtualizes when parent post_gain==0");
            // Barrier with mem_worker_ so any fill() started before virtual_paused latched has completed.
            {
                Source probe;
                probe.clip = clip;
                probe.mute = true;
                m.play(probe);
                wait_for([&] { return probe.stream && probe.stream->opened(); });
                m.stop(probe);
            }
            const size_t avail_frozen = s.stream->available();
            const int64_t pos0 = m.position(s);
            // Advance 60 blocks (~1.28 s > 2.5 full loops of 0.5 s clip) while silent.
            for (int i = 0; i < 60; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            const int64_t pos1 = m.position(s);
            const int64_t wrap_adv = int64_t(std::llround(double(60) * kBlock * double(clip->rate()) / double(kRate)));
            const int64_t expected_wrap = (pos0 + wrap_adv) % clip->length();
            check(m.is_playing(s) && s.stream->available() == avail_frozen && std::llabs(pos1 - expected_wrap) <= 2,
                  "bus loop wrap: stayed playing, wrapped cleanly while silent (pos=%lld exp=%lld, avail %llu->%llu)",
                  (long long)pos1, (long long)expected_wrap, (unsigned long long)avail_frozen, (unsigned long long)s.stream->available());

            // Unmute parent, verify clean audible resume.
            m.set_bus(1, 0, 1.0f, 1.0f);
            m.render(out.data(), kBlock);
            m.collect();
            check(wait_for([&] { return s.stream->opened() && !s.stream->needs_reseek(); }),
                  "bus loop wrap: reseeked cleanly after multi-wrap silence");
            float peak_resumed = 0.0f;
            for (int i = 0; i < 6; i++) {
                wait_for([&] { return s.stream->available() >= size_t(kBlock) * 2; });
                m.render(out.data(), kBlock);
                for (float v : out) peak_resumed = std::max(peak_resumed, std::fabs(v));
                m.collect();
            }
            check(peak_resumed > 0.1f && m.stats().underruns.load() == 0,
                  "bus loop wrap: resumed audible (peak=%.3f, underruns=%llu)",
                  peak_resumed, (unsigned long long)m.stats().underruns.load());

            // Also verify master (AudioListener.volume == 0) virtualizes routed bus voices.
            m.set_listener_volume(0.0f);
            for (int i = 0; i < 8; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(s.stream->virtual_paused.load(), "bus loop wrap: master==0 virtualizes routed bus voice");
            m.set_listener_volume(1.0f);
            m.render(out.data(), kBlock);
            m.collect();
            check(wait_for([&] { return s.stream->opened() && !s.stream->needs_reseek(); }),
                  "bus loop wrap: master unmute reseeked cleanly");
            m.stop(s);
            m.stop_workers();
        }
    }

    // 3. Engine Review M4: short non-looping one-shots (< 10 s) on a silent bus MUST NOT virtualize
    //    (so brief bus mutes never eat their body behind async reseek latency on unmute), while still
    //    stopping cleanly at EOF if the bus stays muted. Long non-looping tracks (>= 10 s) still virtualize.
    {
        const std::vector<uint8_t> short_vbank = make_vorbis_sine_bank(kRate / 2, 440.0, 0.5f);  // 0.5 s (~23.4 blocks)
        auto clip = ClipAudio::load("bus_eof_vorbis", std::make_shared<MemoryBytes>(short_vbank),
                                    LoadType::CompressedInMemory, &err);
        check(clip != nullptr, "bus M4 short non-loop: loaded 0.5 s Vorbis clip");
        if (clip) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.frame_driven = false;
            Mixer m(cfg);
            m.set_bus(1, 0, 0.0f, 1.0f);  // muted before play
            Source s;
            s.clip = clip;
            s.loop = false;
            s.bus_id = 1;
            m.play(s);
            check(wait_for([&] {
                      return s.stream && s.stream->opened() && (!s.stream->wants_fill() || s.stream->producer_done());
                  }),
                  "bus M4 short non-loop: opened");
            std::vector<float> out(size_t(kBlock) * 2);
            for (int i = 0; i < 8; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(m.is_playing(s) && !s.stream->virtual_paused.load(),
                  "bus M4 short non-loop: stays unvirtualized while bus is muted");
            // Unmute bus mid-clip: must output audible samples immediately on the very next block
            // with zero async reseek delay (body not eaten!).
            m.set_bus(1, 0, 1.0f, 1.0f);
            wait_for([&] { return s.stream->available() >= size_t(kBlock) * 2 || s.stream->producer_done(); });
            m.render(out.data(), kBlock);
            m.collect();
            float peak_unmuted = 0.0f;
            for (float v : out) peak_unmuted = std::max(peak_unmuted, std::fabs(v));
            check(!s.stream->needs_reseek() && peak_unmuted > 0.1f,
                  "bus M4 short non-loop: immediate audible output on unmute without reseek (peak=%.3f)",
                  peak_unmuted);
            m.stop(s);

            // Also verify a short non-looping clip kept on a muted bus past EOF stops cleanly at EOF.
            m.set_bus(1, 0, 0.0f, 1.0f);
            m.play(s);
            check(wait_for([&] { return s.stream && s.stream->opened(); }), "bus silent EOF: opened");
            for (int i = 0; i < 33; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(!m.is_playing(s), "bus silent EOF: short non-looping voice stopped cleanly at EOF while silent");
            m.stop_workers();
        }
    }
    // 3b. Long non-looping track (>= 10 s) on a muted bus DOES virtualize cleanly.
    //     Use mono 22050 Hz (10.5 s = 231,525 samples) so encoding stays fast while duration >= 10 s.
    {
        uint32_t long_crc = 0;
        const std::vector<uint8_t> long_vbank =
            make_vorbis_bank_custom(1, 22050, 0.4f, 22050 * 10 + 11025, long_crc);
        auto clip = ClipAudio::load("bus_long_nonloop_vorbis", std::make_shared<MemoryBytes>(long_vbank),
                                    LoadType::CompressedInMemory, &err);
        check(clip != nullptr, "bus M4 long non-loop: loaded 10.5 s Vorbis clip");
        if (clip) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.frame_driven = false;
            Mixer m(cfg);
            m.set_bus(1, 0, 0.0f, 1.0f);
            Source s;
            s.clip = clip;
            s.loop = false;
            s.bus_id = 1;
            m.play(s);
            check(wait_for([&] { return s.stream && s.stream->opened(); }), "bus M4 long non-loop: opened");
            std::vector<float> out(size_t(kBlock) * 2);
            for (int i = 0; i < 8; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(m.is_playing(s) && s.stream->virtual_paused.load(),
                  "bus M4 long non-loop: >=10 s non-looping track virtualizes on muted bus");
            m.stop(s);
            m.stop_workers();
        }
    }

    // 4. Safety guardrails: bus with post_gain==0 MUST NOT virtualize if output_tap or send is active.
    {
        auto clip = ClipAudio::load("bus_tap_guard_vorbis", std::make_shared<MemoryBytes>(vbank),
                                    LoadType::CompressedInMemory, &err);
        check(clip != nullptr, "bus guard: loaded 2 s Vorbis clip");
        if (clip) {
            MixerConfig cfg;
            cfg.rate = kRate;
            cfg.block = kBlock;
            cfg.frame_driven = false;
            Mixer m(cfg);
            m.set_bus(1, 0, 1.0f, 0.0f);
            m.set_bus_tap(1, true, /*input=*/false);
            Source s;
            s.clip = clip;
            s.loop = true;
            s.bus_id = 1;
            m.play(s);
            check(wait_for([&] { return s.stream && s.stream->opened(); }), "bus guard: opened");
            std::vector<float> out(size_t(kBlock) * 2);
            for (int i = 0; i < 10; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(!s.stream->virtual_paused.load(),
                  "bus guard: active output_tap prevents post_gain==0 virtualization");
            // Turning off output_tap lets it virtualize cleanly.
            m.set_bus_tap(1, false, /*input=*/false);
            for (int i = 0; i < 10; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(s.stream->virtual_paused.load(),
                  "bus guard: disabling output_tap allows post_gain==0 virtualization");
            // Adding an active send to an audible target bus wakes the post_gain==0 bus back up.
            m.set_bus(2, 0, 1.0f, 1.0f);
            m.set_bus_send(1, 2, 0.5f);
            m.render(out.data(), kBlock);
            m.collect();
            check(wait_for([&] { return s.stream->opened() && !s.stream->needs_reseek(); }) &&
                      !s.stream->virtual_paused.load(),
                  "bus guard: active bus send prevents post_gain==0 virtualization");
            // Setting pre-fader gain==0 still virtualizes even when a send exists (pre-fader zeroes before sends).
            m.set_bus(1, 0, 0.0f, 0.0f);
            for (int i = 0; i < 10; i++) {
                m.render(out.data(), kBlock);
                m.collect();
            }
            check(s.stream->virtual_paused.load(),
                  "bus guard: pre-fader gain==0 still virtualizes despite active send");
            m.stop(s);
            m.stop_workers();
        }
    }
}

// Brief (~280 ms) real-time scheduling & live-refill smoke test: exercises wall-clock pacing across
// a 250 ms ring (11,025 frames at 44.1 kHz) so rendering 12 * 1024 = 12,288 frames exceeds the full
// ring capacity and genuinely requires live worker refills during run_realtime() with 0 underruns.
void test_realtime_scheduling_smoke() {
    std::printf("Real-time scheduling & live-refill smoke test:\n");
    BankSpec spec;
    spec.samples = 44100;
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * (f % spec.samples))]) / 32768.0f; };

    std::string err;
    auto ok_bytes = std::make_shared<LoggedBytes>(bank);
    ClipAudio::set_read_ahead(4096, 8 << 20);
    auto ok_clip = ClipAudio::load("rt_smoke_ok", ok_bytes, LoadType::Streaming, &err);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);

    // Minimum clamped ring is 250 ms (11,025 frames at 44.1 kHz). Wait until initial post-open fill
    // finishes (!wants_fill()) before recording reads_before, then render 12 * 1024 = 12,288 frames
    // (~279 ms > 11,025 frames) so a live worker refill MUST occur during run_realtime() to avoid underrun.
    MixerConfig cfg = RtRig::cfg(44100);
    cfg.stream_buffer_ms = 250;
    RtRig rig(cfg);
    Source s;
    s.clip = ok_clip;
    s.loop = true;
    rig.mixer.play(s);
    check(wait_for([&] { return s.stream && s.stream->opened() && !s.stream->wants_fill(); }),
          "rt smoke: stream opened and filled on worker");
    auto read_count = [&] {
        std::lock_guard<std::mutex> lock(ok_bytes->mutex);
        return ok_bytes->reads.size();
    };
    const size_t reads_before = read_count();
    run_realtime(rig, 12 * 1024);  // ~279 ms wall-clock paced rendering (> 250 ms ring capacity)
    const size_t reads_after = read_count();
    const int64_t s0 = rig.first_sound();
    bool exact = s0 == 0;
    for (int64_t f = 0; exact && f < 12 * 1024; f++) exact = rig.l(f) == clip_l(f);
    check(exact && reads_after > reads_before && rig.mixer.stats().underruns.load() == 0,
          "rt smoke: 12 real-time paced blocks played bit-exact with live worker refill (%llu -> %llu reads) and 0 "
          "underruns (s0=%lld underruns=%llu)",
          (unsigned long long)reads_before, (unsigned long long)reads_after, (long long)s0,
          (unsigned long long)rig.mixer.stats().underruns.load());
    rig.mixer.stop(s);
    rig.mixer.stop_workers();
}

int main() {
    run_case("test_realtime_scheduling_smoke", test_realtime_scheduling_smoke);
    run_case("test_vita_core2_underrun_and_start_silent_fixes", test_vita_core2_underrun_and_start_silent_fixes);
    run_case("test_fast_open_mixer_decodable_while_mem_worker_busy", test_fast_open_mixer_decodable_while_mem_worker_busy);
    run_case("test_pending_burst_decode_once_and_live_stream_upgrade", test_pending_burst_decode_once_and_live_stream_upgrade);
    run_case("test_skip_zero_and_underrun_fast_path", test_skip_zero_and_underrun_fast_path);
    run_case("test_reseek_slot_reservation_and_mem_worker_priority", test_reseek_slot_reservation_and_mem_worker_priority);
    run_case("test_ring_buffer_pool_and_mixer_reuse", test_ring_buffer_pool_and_mixer_reuse);
    run_case("test_vorbis_dsp_pool_and_reuse", test_vorbis_dsp_pool_and_reuse);
    run_case("test_urgent_load_critical_vs_low_give_way", test_urgent_load_critical_vs_low_give_way);
    run_case("test_burst_opens_skip_healthy_rest_and_mem_preempts", test_burst_opens_skip_healthy_rest_and_mem_preempts);
    run_case("test_vorbis_coarse_seek_bit_exact", test_vorbis_coarse_seek_bit_exact);
    run_case("test_mem_worker_low_fills_and_prewarm_preemption", test_mem_worker_low_fills_and_prewarm_preemption);
    run_case("test_decode_once_preempted_by_urgent_load", test_decode_once_preempted_by_urgent_load);
    run_case("test_decode_once_stress", test_decode_once_stress);
    run_case("test_decode_once_tight_budget_and_shutdown", test_decode_once_tight_budget_and_shutdown);
    run_case("test_decode_once_hot_vs_cold_stream", test_decode_once_hot_vs_cold_stream);
    run_case("test_stream_underrun", test_stream_underrun);
    run_case("test_underrun_records", test_underrun_records);
    run_case("test_streamer_promotion_reserve", test_streamer_promotion_reserve);
    run_case("first_play_tests", first_play_tests);
    run_case("first_play_review_tests", first_play_review_tests);
    run_case("start_record_tests", start_record_tests);
    run_case("test_mixer_thread_no_alloc_destroy", test_mixer_thread_no_alloc_destroy);
    run_case("test_unreferenced_streams_freed_by_worker", test_unreferenced_streams_freed_by_worker);
    run_case("test_mixer_thread_no_alloc_voice_finish", test_mixer_thread_no_alloc_voice_finish);
    run_case("test_compressed_in_memory_vorbis_no_alloc", test_compressed_in_memory_vorbis_no_alloc);
    run_case("test_virtual_compressed_voice_storm", test_virtual_compressed_voice_storm);
    run_case("test_loader_to_streamer_handoff", test_loader_to_streamer_handoff);
    run_case("test_worker_thread_log_cleanup", test_worker_thread_log_cleanup);
    run_case("test_mixer_thread_no_alloc_voice_burst", test_mixer_thread_no_alloc_voice_burst);
    run_case("test_concurrent_loader_out_of_range_start", test_concurrent_loader_out_of_range_start);
    run_case("test_slow_file_read_in_memory_loop", test_slow_file_read_in_memory_loop);
    run_case("test_cached_play_notification_race", test_cached_play_notification_race);
    run_case("test_mem_worker_start_interleaving", test_mem_worker_start_interleaving);
    run_case("test_orphaned_set_stream_released", test_orphaned_set_stream_released);
    run_case("test_streaming_stall_resilience", test_streaming_stall_resilience);
    run_case("test_vorbis_setup_prewarm", test_vorbis_setup_prewarm);
    run_case("test_streaming_prewarm_and_cleanup", test_streaming_prewarm_and_cleanup);
    run_case("test_urgent_open_priority_over_healthy_rest", test_urgent_open_priority_over_healthy_rest);
    run_case("test_late_open_cursor_catchup", test_late_open_cursor_catchup);
    run_case("test_cancel_load_erases_prime_queue", test_cancel_load_erases_prime_queue);
    run_case("test_unpublished_prefill_not_drained", test_unpublished_prefill_not_drained);
    run_case("test_virtual_worker_stream_resync", test_virtual_worker_stream_resync);
    run_case("test_deferred_compressed_in_memory_catchup", test_deferred_compressed_in_memory_catchup);
    run_case("test_silent_voice_virtualization_and_lazy_prefill", test_silent_voice_virtualization_and_lazy_prefill);
    run_case("test_bus_silent_stream_virtualization", test_bus_silent_stream_virtualization);
    return finish_suite("audio_mixer_streamer");
}
