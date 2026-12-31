// Audio priming, shared read-ahead budgets, mixed-codec budgets, and primed-SFX upgrade tests.
#include "mixer_test_common.h"

namespace {

using namespace radical::audio_test;

void prime_tests() {
    std::printf("Priming, and streams opened from memory:\n");
    BankSpec spec;
    spec.samples = 60000;
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
    // A streaming clip of `bytes`, deferred as the engine makes it: its bank is opened when it is read.
    auto deferred = [](const char* name, std::shared_ptr<Bytes> bytes, int64_t samples) {
        return ClipAudio::deferred(name, LoadType::Streaming, 2, 44100, samples,
                                   [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; },
                                   Codec::PCM16);
    };
    {
        // A prime keeps what a stream's first part needs (4096 frames of PCM16 stereo: 16 KiB), within the primes'
        // share of the budget; a clip read for a play still keeps its read-ahead from the rest. A prime whose start
        // doesn't fit leaves its clip unread, so its first play reads it and keeps its start in the shared budget
        // (radical#42 review: a clip primed with its header alone could never keep it, and every play read the disk).
        ClipAudio::set_read_ahead(32 * 1024, 100000, 40000);
        std::vector<std::shared_ptr<ClipAudio>> primed;
        std::vector<std::shared_ptr<LoggedBytes>> files;
        std::vector<ClipAudio::ReadTimes> times(4);
        for (const char* n : {"p1", "p2", "p3", "p4"}) {
            files.push_back(std::make_shared<LoggedBytes>(bank));
            primed.push_back(deferred(n, files.back(), spec.samples));
            primed.back()->read(&times[primed.size() - 1], nullptr, 4096);
        }
        const uint64_t k1 = primed[0]->read_ahead_bytes(), k2 = primed[1]->read_ahead_bytes();
        const uint64_t by_primes = ClipAudio::read_ahead_primed();
        check(k1 == 16384 && k2 == 16384 && by_primes == 32768 && primed[2]->state() == ClipAudio::State::Pending &&
                  times[2].no_room && times[2].read && !primed[2]->primed() && times[3].no_room && !times[3].read &&
                  files[3]->reads.empty() && primed[3]->state() == ClipAudio::State::Pending,
              "primes keep 16 KiB each up to their share (40000 bytes: %llu, %llu); the third doesn't fit and is left "
              "unread, the fourth too, without a read of its file", (unsigned long long)k1, (unsigned long long)k2);
        auto played = deferred("played", std::make_shared<LoggedBytes>(bank), spec.samples);
        played->read();
        primed[2]->read();  // its first play
        const uint64_t kp = played->read_ahead_bytes(), k3 = primed[2]->read_ahead_bytes();
        check(kp > 16384 && k3 == kp && primed[2]->ready() && !primed[2]->primed() && primed[2]->start_cached(0, 4096) &&
                  ClipAudio::read_ahead_used() == 32768 + kp + k3,
              "a clip read for a play keeps %llu bytes beside them; so does the clip the primes had no room for, at its "
              "first play (%llu): its later plays open from memory", (unsigned long long)kp, (unsigned long long)k3);
        check(primed[0]->start_cached(0, 4096) && !primed[0]->start_cached(1, 4096) && played->start_cached(4000, 4096),
              "start_cached: a prime covers a stream's first part from frame 0, not from frame 1");
        primed.clear();
        played.reset();
        check(ClipAudio::read_ahead_used() == 0 && ClipAudio::read_ahead_primed() == 0,
              "freed clips give their read-ahead back, primes' included");
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    }
    {
        // The shortest clips are primed first; frame-driven runs don't prime.
        std::mutex m;
        std::vector<std::string> order;
        auto logged = [&](const char* name, int64_t samples) {
            BankSpec bs;
            bs.samples = int(samples);
            auto bytes = std::make_shared<LoggedBytes>(make_bank(bs));
            return ClipAudio::deferred(name, LoadType::Streaming, 2, 44100, samples,
                                       [bytes, name, &m, &order](std::string*, double*) -> std::shared_ptr<Bytes> {
                                           std::lock_guard<std::mutex> lock(m);
                                           order.push_back(name);
                                           return bytes;
                                       });
        };
        RtRig rig(44100);
        auto a = logged("5000", 5000), b = logged("1000", 1000), c = logged("3000", 3000);
        const bool queued = rig.mixer.prime_clip(a) && rig.mixer.prime_clip(b) && rig.mixer.prime_clip(c);
        const bool again = rig.mixer.prime_clip(b);
        wait_for([&] { return a->ready() && b->ready() && c->ready(); });
        wait_for([&] { return rig.mixer.prime_stats().primed == 3; });  // counted after the clip is shown read
        std::string got;
        for (const std::string& n : order) got += (got.empty() ? "" : ", ") + n;
        const Mixer::PrimeStats ps = rig.mixer.prime_stats();
        check(queued && !again && got == "1000, 3000, 5000" && ps.primed == 3 && b->primed(),
              "three clips primed, the shortest first: %s (a clip queued twice is primed once)", got.c_str());
        Rig fd(44100);
        auto d = logged("fd", 1000);
        check(!fd.mixer.prime_clip(d) && d->state() == ClipAudio::State::Pending,
              "a frame-driven mixer doesn't prime (its reads stay at the Play)");
    }
    {
        // A primed clip's first Play opens from memory: the voice starts at the next DSP block, bit-exact,
        // even when the backing disk is completely stalled.
        auto bytes = std::make_shared<HoldBytes>(bank);
        auto clip = deferred("primed", bytes, spec.samples);
        RtRig rig(44100);
        rig.mixer.prime_clip(clip);
        wait_for([&] { return clip->ready(); });
        const int reads_after_prime = bytes->reads.load();
        bytes->hold = true;  // the disk is completely stalled: an open that read it would block
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        const bool opened_while_held = wait_for([&] { return s.stream && s.stream->opened(); });
        rig.run(4 * 1024);
        int started = 0;
        int64_t delay = 0;
        rig.mixer.take_starts(started, delay);
        const int64_t s0 = rig.first_sound();
        bool exact = s0 >= 0;
        for (int64_t f = 0; exact && f < 2048; f++) exact = rig.l(s0 + f) == clip_l(f);
        const bool no_disk_open = bytes->reads.load() == reads_after_prime;
        bytes->hold = false;
        check(clip->primed() && opened_while_held && no_disk_open && started == 1 && delay <= 1024 && exact,
              "a primed clip's first Play, with disk held: opened from memory with 0 disk reads, sounds %lld frames "
              "after its Play (at most a block), from frame 0 exactly", (long long)delay);
        rig.mixer.stop(s);
        rig.mixer.stop_workers();
    }
    {
        // A stream whose start is in memory doesn't wait for the streams that play to be half full: with two
        // playing streams below half on a stalled disk (`a1` parked in its top-up, `a2` held as a barrier),
        // a cached first play opens right after `a1`'s top-up finishes — BEFORE `a2`'s urgent top-up even runs!
        auto slow1 = std::make_shared<HoldBytes>(bank);
        auto slow2 = std::make_shared<HoldBytes>(bank);
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // the header alone: their refills read the disk
        auto starved1 = ClipAudio::load("starved1", slow1, LoadType::Streaming, &err);
        auto starved2 = ClipAudio::load("starved2", slow2, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto cached = ClipAudio::load("cached", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        RtRig rig(44100);
        Source a1, a2, b;
        a1.clip = starved1;
        a1.loop = true;
        a2.clip = starved2;
        a2.loop = true;
        rig.mixer.play(a1);
        rig.mixer.play(a2);
        wait_for([&] {
            return a1.stream && a1.stream->opened() && a1.stream->available() > 20000 &&
                   a2.stream && a2.stream->opened() && a2.stream->available() > 20000;
        });
        // Drain a1 one block more than a2 so both are below half (`urgent`) and a1 always sorts before a2.
        slow1->waiting = false;
        slow1->hold = true;
        slow2->waiting = false;
        slow2->hold = true;
        rig.mixer.pause(a2);
        render_block(rig);
        rig.mixer.unpause(a2);
        for (int i = 0; i < 16 && (!slow1->waiting.load() || !a2.stream->low()); i++) {
            render_block(rig);
            if (!slow1->waiting.load() && a1.stream->wants_fill()) slow1->wait_waiting(50);
        }
        const bool parked_low = slow1->waiting.load() && a1.stream->low() && a2.stream->low();
        b.clip = cached;
        rig.mixer.play(b);
        int started = 0;
        int64_t delay = 0;
        rig.mixer.take_starts(started, delay);
        // Release a1 while keeping a2 held: streamer finishes a1's top-up and MUST open `b` via cached_pending_
        // BEFORE blocking on a2's urgent top-up!
        slow1->hold = false;
        const bool b_opened = wait_for([&] { return b.stream && b.stream->opened(); });
        const bool a2_hit_barrier = slow2->wait_waiting();
        rig.run(2 * 1024);
        rig.mixer.take_starts(started, delay);
        slow2->hold = false;
        check(parked_low && b_opened && a2_hit_barrier && started == 1 && delay <= 2 * 1024,
              "a stream that plays below half its ring on a stalled disk: a cached first play opens right after the "
              "top-up in progress (before the next urgent top-up) and sounds %lld frames after its Play",
              (long long)delay);
        rig.mixer.stop(a1);
        rig.mixer.stop(a2);
        rig.mixer.stop(b);
        rig.mixer.stop_workers();
    }
    {
        // A Play of a clip still queued to be primed reads it for the play, ahead of the primes queued before it.
        // Gate the first (shortest) prime deterministically so clips 1..5 are queued behind it, then wait until
        // streamer_ pushes the Play into load_queue_ before releasing clip 0.
        RtRig rig(44100);
        constexpr int kClips = 4;
        std::vector<std::shared_ptr<ClipAudio>> clips;
        auto first_bytes = std::make_shared<HoldBytes>(make_bank(BankSpec()));
        first_bytes->hold = true;
        auto rest_bytes = std::make_shared<HoldBytes>(make_bank(BankSpec()));
        clips.push_back(deferred("queued0", first_bytes, 1000));
        rig.mixer.prime_clip(clips.back());
        const bool loader_on_first = first_bytes->wait_waiting();
        for (int i = 1; i < kClips; i++) {
            clips.push_back(deferred("queued", rest_bytes, 1000 + i));  // the last is primed last
            rig.mixer.prime_clip(clips.back());
        }
        Source s;
        s.clip = clips.back();
        rig.mixer.play(s);
        const bool urgent_queued = wait_for([&] { return rig.mixer.urgent_load_queue_size_for_test() >= 1; });
        first_bytes->hold = false;
        wait_for([&] { return clips.back()->ready(); });
        int primed = 0;
        for (const auto& c : clips) primed += c->primed();
        check(loader_on_first && urgent_queued && clips.back()->ready() && !clips.back()->primed() && primed == 1,
              "a Play of the last of %d clips queued to be primed: read for the play ahead of queued primes (%d "
              "primed before it)", kClips, primed);
        wait_for([&] { return rig.mixer.prime_stats().primed + rig.mixer.prime_stats().played_first == kClips; });
        const Mixer::PrimeStats ps = rig.mixer.prime_stats();
        check(ps.primed == kClips - 1 && ps.played_first == 1,
              "then the other %d are primed (%llu), and it isn't read again (%llu read for a play first)",
              kClips - 1, (unsigned long long)ps.primed, (unsigned long long)ps.played_first);
        rig.mixer.stop(s);
        rig.mixer.stop_workers();
    }
}

void prime_review_tests() {
    std::printf("Priming, review fixes (radical#42):\n");
    BankSpec spec;
    spec.samples = 60000;
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
    auto deferred = [](const char* name, std::shared_ptr<Bytes> bytes, int64_t samples) {
        return ClipAudio::deferred(name, LoadType::Streaming, 2, 44100, samples,
                                   [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; });
    };
    {
        // An older voice plays, below half its ring after its disk stalled, when a new stream whose start is in
        // memory opens. The new stream's first read of the disk comes after the older stream's top-up, so the
        // older voice is topped up past half BEFORE the new stream stalls on disk, and rides through 12 rendered
        // blocks (~279 ms of simulated audio) while the new stream's disk read is held with 0 underruns.
        std::vector<uint8_t> quiet = make_bank(spec);  // the new clip is silent: the output is the older voice's
        std::fill(quiet.begin() + 0x3c + 8, quiet.end(), uint8_t(0));
        std::string err;
        auto old_bytes = std::make_shared<HoldBytes>(bank);
        ClipAudio::set_read_ahead(4096, 8 << 20);  // the header alone: its refills read the disk
        auto older = ClipAudio::load("older", old_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto new_bytes = std::make_shared<HoldBytes>(quiet);
        auto fresh = ClipAudio::load("new", new_bytes, LoadType::Streaming, &err);
        RtRig rig(44100);
        Source a, b;
        a.clip = older;
        a.loop = true;
        rig.mixer.play(a);
        wait_for([&] { return a.stream && a.stream->opened() && a.stream->available() > 20000; });
        old_bytes->waiting = false;
        old_bytes->hold = true;  // its disk stalls: the streamer's next top-up of it waits
        for (int i = 0; i < 20 && !old_bytes->waiting.load(); i++) {
            render_block(rig);
            if (a.stream->wants_fill()) old_bytes->wait_waiting(50);
        }
        // Drain until about 2,600 of its 22,050 frames are left: after the top-up that waited (+8192) it still
        // has < 11,025 (below half), so streamer MUST top it up again before starting `fresh`'s held disk read.
        while (a.stream->available() > 2600) render_block(rig);
        new_bytes->waiting = false;
        new_bytes->hold = true;  // simulates a slow/stalled first disk read for `fresh`
        b.clip = fresh;
        rig.mixer.play(b);
        old_bytes->hold = false;
        const bool new_hit_disk = new_bytes->wait_waiting();
        // While `fresh` is STILL blocked on its first disk read, `older` already received its urgent top-up
        // (>= 14,000 frames) and can render 12 blocks (~279 ms of audio) without underrunning!
        const size_t avail_during_stall = a.stream->available();
        for (int i = 0; i < 12; i++) render_block(rig);
        new_bytes->hold = false;
        for (int i = 0; i < 12; i++) {
            wait_for([&] { return a.stream->available() >= 1024; });
            render_block(rig);
        }
        const int64_t s0 = rig.first_sound();
        int64_t bad = -1;
        const int64_t total = int64_t(rig.out.size() / 2);
        for (int64_t f = s0; s0 >= 0 && f < total && bad < 0; f++)
            if (rig.l(f) != clip_l((f - s0) % spec.samples)) bad = f - s0;
        check(fresh->start_cached(0, 4096) && new_hit_disk && avail_during_stall >= 14000 && s0 >= 0 && bad < 0 &&
                  old_bytes->waiting.load(),
              "an older voice below half its ring, and a new stream with its start in memory whose first disk read "
              "stalls: older topped up first (%llu frames buffered), never underruns (%lld frames exact%s)",
              (unsigned long long)avail_during_stall, (long long)(total - std::max<int64_t>(0, s0)),
              bad >= 0 ? (", first wrong at " + std::to_string(bad)).c_str() : "");
        rig.mixer.stop(a);
        rig.mixer.stop(b);
        rig.mixer.stop_workers();
    }
    {
        // The other way round: older voices at half their ring or more on a stalled disk (`a1` parked in its
        // `rest` fill, `a2` held as a barrier), and a new stream whose start is in memory (4,096 frames). The new
        // stream opens and completes its first top-up (> 10,000 frames) BEFORE `a2`'s `rest` top-up even runs,
        // and never underruns.
        std::vector<uint8_t> quiet = make_bank(spec);  // the older clips are silent: the output is the new voice's
        std::fill(quiet.begin() + 0x3c + 8, quiet.end(), uint8_t(0));
        std::string err;
        auto old1_bytes = std::make_shared<HoldBytes>(quiet);
        auto old2_bytes = std::make_shared<HoldBytes>(quiet);
        ClipAudio::set_read_ahead(4096, 8 << 20);
        auto older1 = ClipAudio::load("older1, silent", old1_bytes, LoadType::Streaming, &err);
        auto older2 = ClipAudio::load("older2, silent", old2_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto fresh = ClipAudio::load("new", std::make_shared<HoldBytes>(bank), LoadType::Streaming, &err);
        RtRig rig(44100);
        Source a1, a2, b;
        a1.clip = older1;
        a1.loop = true;
        a2.clip = older2;
        a2.loop = true;
        rig.mixer.play(a1);
        rig.mixer.play(a2);
        wait_for([&] {
            return a1.stream && a1.stream->opened() && a1.stream->available() > 20000 &&
                   a2.stream && a2.stream->opened() && a2.stream->available() > 20000;
        });
        // Drain a1 1 block more than a2 so both are healthy (>= half, in `rest`) and a1 sorts before a2.
        old1_bytes->waiting = false;
        old1_bytes->hold = true;
        old2_bytes->waiting = false;
        old2_bytes->hold = true;
        rig.mixer.pause(a2);
        render_block(rig);
        rig.mixer.unpause(a2);
        for (int i = 0; i < 6; i++) render_block(rig);
        const bool old_parked = old1_bytes->wait_waiting() && !a1.stream->low() && !a2.stream->low();
        b.clip = fresh;
        const size_t from = rig.out.size() / 2;
        rig.mixer.play(b);
        // Release a1 while keeping a2 held: `fresh` opens from memory AND completes its `fresh` top-up
        // (> 10,000 frames) BEFORE streamer touches a2's held `rest` top-up!
        old1_bytes->hold = false;
        const bool fresh_topped_first = wait_for([&] {
            return b.stream && b.stream->opened() && b.stream->available() >= 10000;
        });
        old2_bytes->hold = false;
        for (int i = 0; i < 16; i++) {
            wait_for([&] {
                return a1.stream->available() >= 1024 && a2.stream->available() >= 1024 && b.stream->available() >= 1024;
            });
            render_block(rig);
        }
        int64_t s0 = -1;
        for (size_t i = from; i < rig.out.size() / 2 && s0 < 0; i++)
            if (rig.out[2 * i] != 0) s0 = int64_t(i);
        int64_t bad = -1;
        const int64_t total = int64_t(rig.out.size() / 2);
        for (int64_t f = s0; s0 >= 0 && f < total && f - s0 < spec.samples && bad < 0; f++)
            if (rig.l(f) != clip_l(f - s0)) bad = f - s0;
        check(fresh->start_cached(0, 4096) && old_parked && fresh_topped_first && s0 >= 0 && bad < 0 &&
                  rig.mixer.stats().underruns.load() == 0,
              "an older voice at half its ring or more on a stalled disk, and a new stream with its start in memory: "
              "the new voice tops up first and never underruns (%lld frames exact%s)",
              (long long)(total - std::max<int64_t>(0, s0)),
              bad >= 0 ? (", first wrong at " + std::to_string(bad)).c_str() : "");
        rig.mixer.stop(a1);
        rig.mixer.stop(a2);
        rig.mixer.stop(b);
        rig.mixer.stop_workers();
    }
    {
        // The loader waits to prime while a read the frame waits for is in progress, and a Play queued meanwhile wakes
        // it: its clip is read at once, not after the wait. The prime doesn't start while the read goes on,
        // and starts once it has ended and kPrimeQuietMs have passed.
        RtRig rig(44100);
        auto a_bytes = std::make_shared<HoldBytes>(bank), b_bytes = std::make_shared<HoldBytes>(bank);
        auto a = deferred("prime", a_bytes, spec.samples), b = deferred("played", b_bytes, spec.samples);
        auto fg = std::make_unique<io::ForegroundRead>();
        rig.mixer.prime_clip(a);
        std::this_thread::yield();
        Source s;
        s.clip = b;
        rig.mixer.play(s);
        const double t0 = now_seconds();
        wait_for([&] { return b->ready(); });
        const double waited = now_seconds() - t0;
        // Not woken, the Play would wait out the foreground read below.
        check(b->ready() && waited < 0.4 && a_bytes->reads.load() == 0,
              "a Play while the loader waits to prime: its clip is read in %.0f ms; the prime hasn't read", waited * 1000);
        // Hold foreground read past kPrimeQuietMs (50 ms) to prove prime stays held for all of it.
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        const bool held = a_bytes->reads.load() == 0 && a->state() == ClipAudio::State::Pending;
        const double t1 = now_seconds();
        fg.reset();
        wait_for([&] { return a->ready(); });
        const double after = now_seconds() - t1;
        check(held && a->ready() && a->primed() && after >= 0.045,
              "a foreground read of 60 ms holds the prime for all of it; it is primed %.0f ms after the read ends",
              after * 1000);
        rig.mixer.stop(s);
    }
    {
        // An open from memory reads no file. A PCM stream from frame 2048 of a clip whose prime kept 4096 frames
        // decodes the 2048 in memory, stops short of the file and stays unopened; the open that may read goes on from
        // there, and the stream is the clip's frames exactly.
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto bytes = std::make_shared<LoggedBytes>(bank);
        auto clip = deferred("pcm", bytes, spec.samples);
        clip->read(nullptr, nullptr, 4096);
        const size_t reads = bytes->reads.size();
        Stream st(clip, 2048, false);
        const Stream::Opening r1 = st.open(22050, 4096, nullptr, true);
        const bool short_of_file = r1 == Stream::Opening::NeedsFile && st.needs_file() && !st.settled() &&
                                   bytes->reads.size() == reads;
        const Stream::Opening r2 = st.open(22050, 4096, nullptr, false);
        std::vector<float> got(4096 * 2);
        const size_t n = st.read(got.data(), 4096);
        bool exact = n == 4096;
        for (size_t f = 0; exact && f < n; f++) exact = got[2 * f] == clip_l(int64_t(2048 + f));
        check(clip->primed() && short_of_file && r2 == Stream::Opening::Opened && bytes->reads.size() > reads && exact,
              "PCM from frame 2048 of a 4,096-frame prime: the open from memory stops short of the file (no read), the "
              "next open reads it and the stream is exact (%llu frames)", (unsigned long long)n);
    }
    {
        // A Vorbis clip whose start is loud and the rest near silence: start_cached's estimate (the sound's mean bytes
        // a frame) says its first part is in memory, but its first packets are larger. The open from memory reads no
        // file and stops; the open after reads the file, and the stream decodes as the clip held in memory does.
        int64_t samples = 0;
        const std::vector<uint8_t> vbank = make_vorbis_bank(110250, 12288, &samples);
        auto bytes = std::make_shared<LoggedBytes>(vbank);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto clip = ClipAudio::deferred("vorbis", LoadType::Streaming, 2, 44100, samples,
                                        [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; });
        clip->read(nullptr, nullptr, 4096);
        std::string err;
        auto whole = ClipAudio::load("vorbis in memory", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory,
                                     &err);
        std::vector<float> want(4096 * 2);
        auto dec = whole ? whole->open(0) : nullptr;
        const int64_t wn = dec ? dec->read(want.data(), 4096) : 0;
        const size_t reads = bytes->reads.size();
        Stream st(clip, 0, false);
        const Stream::Opening r1 = st.open(22050, 4096, nullptr, true);
        const bool short_of_file = r1 == Stream::Opening::NeedsFile && bytes->reads.size() == reads;
        const Stream::Opening r2 = st.open(22050, 4096, nullptr, false);
        std::vector<float> got(4096 * 2);
        const size_t n = st.read(got.data(), 4096);
        bool exact = n == 4096 && wn == 4096;
        for (size_t i = 0; exact && i < n * 2; i++) exact = got[i] == want[i];
        check(clip->ready() && clip->codec() == Codec::Vorbis && clip->start_cached(0, 4096) && short_of_file &&
                  r2 == Stream::Opening::Opened && bytes->reads.size() > reads && exact,
              "Vorbis, a loud start in a quiet clip (%llu of %llu bytes kept): start_cached says yes, the open from "
              "memory stops short of the file (no read), the next open reads it; %llu frames as decoded in memory",
              (unsigned long long)clip->read_ahead_bytes(), (unsigned long long)(vbank.size()), (unsigned long long)n);
    }
}

// --- Start records, review fixes (radical#42) ---------------------------------------------------------------

void test_prime_shared_budget_short_circuit() {
    // 2. Prime short-circuit must check the shared read-ahead budget as well as the prime budget,
    // and keep == 0 must not poison g_prime_miss.
    BankSpec spec;
    spec.samples = 20000;  // 80 KiB PCM16
    const std::vector<uint8_t> bank = make_bank(spec);
    // 2a: 64 KiB total read-ahead budget, 32 KiB prime budget. Fill all 64 KiB with non-prime reads
    // so prime_used == 0 (32 KiB prime budget "free") while total read-ahead has 0 bytes left.
    {
        ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 32 * 1024);
        std::string err;
        auto play1 = ClipAudio::load("play1", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        auto play2 = ClipAudio::load("play2", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        std::vector<std::shared_ptr<LoggedBytes>> prime_bytes;
        std::vector<std::shared_ptr<ClipAudio>> prime_clips;
        int reads_count = 0, no_room_count = 0;
        for (int i = 0; i < 5; i++) {
            auto b = std::make_shared<LoggedBytes>(bank);
            auto c = ClipAudio::deferred("p", LoadType::Streaming, 2, 44100, spec.samples,
                                         [b](std::string*, double*) -> std::shared_ptr<Bytes> { return b; },
                                         Codec::PCM16);
            ClipAudio::ReadTimes t;
            c->read(&t, nullptr, 4096);
            reads_count += !b->reads.empty();
            no_room_count += t.no_room;
            prime_bytes.push_back(b);
            prime_clips.push_back(c);
        }
        check(play1 && play2 && ClipAudio::read_ahead_primed() == 0 && no_room_count == 5 && reads_count == 1,
              "2a: total read-ahead full (prime share untouched): 5 primes all no_room (%d), only 1 read disk (%d)",
              no_room_count, reads_count);
    }
    // 2b: a prime with keep == 0 (0-sample bank) must not set g_prime_miss to 0 and disable skipping.
    {
        ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 32 * 1024);
        BankSpec empty_spec;
        empty_spec.samples = 0;
        auto empty_bytes = std::make_shared<LoggedBytes>(make_bank(empty_spec));
        auto empty_clip = ClipAudio::deferred("empty", LoadType::Streaming, 2, 44100, 0,
                                              [empty_bytes](std::string*, double*) -> std::shared_ptr<Bytes> {
                                                  return empty_bytes;
                                              });
        ClipAudio::ReadTimes te;
        empty_clip->read(&te, nullptr, 4096);  // keep == 0
        // Fill the 32 KiB prime budget with two 16 KiB primes.
        auto fill1 = ClipAudio::deferred("f1", LoadType::Streaming, 2, 44100, spec.samples,
                                         [&](std::string*, double*) -> std::shared_ptr<Bytes> {
                                             return std::make_shared<LoggedBytes>(bank);
                                         });
        auto fill2 = ClipAudio::deferred("f2", LoadType::Streaming, 2, 44100, spec.samples,
                                         [&](std::string*, double*) -> std::shared_ptr<Bytes> {
                                             return std::make_shared<LoggedBytes>(bank);
                                         });
        fill1->read(nullptr, nullptr, 4096);
        fill2->read(nullptr, nullptr, 4096);
        auto b1 = std::make_shared<LoggedBytes>(bank), b2 = std::make_shared<LoggedBytes>(bank);
        auto m1 = ClipAudio::deferred("m1", LoadType::Streaming, 2, 44100, spec.samples,
                                      [b1](std::string*, double*) -> std::shared_ptr<Bytes> { return b1; });
        auto m2 = ClipAudio::deferred("m2", LoadType::Streaming, 2, 44100, spec.samples,
                                      [b2](std::string*, double*) -> std::shared_ptr<Bytes> { return b2; });
        ClipAudio::ReadTimes t1, t2;
        m1->read(&t1, nullptr, 4096);
        m2->read(&t2, nullptr, 4096);
        check(te.no_room && t1.no_room && t2.no_room && !b1->reads.empty() && b2->reads.empty(),
              "2b: keep==0 prime does not poison g_prime_miss: after budget fills, next prime reads (%d) and the one "
              "after skips without reading (%d)", int(!b1->reads.empty()), int(b2->reads.empty()));
    }
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
}

void test_prime_smaller_clip_fits_after_large_miss() {
    // R5. Shared-budget prime shortcut must not skip a smaller prime (stereo, short, or mono) that fits
    // after a larger (8-channel) prime missed.
    ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 24 * 1024);  // 24 KiB prime share: fits stereo 16 KiB, not 8-ch ~32 KiB
    BankSpec s8;
    s8.channels = 8;
    s8.channel_chunk = 8;
    s8.samples = 8000;
    const std::vector<uint8_t> bank8 = make_bank(s8);
    BankSpec s2;
    s2.channels = 2;
    s2.samples = 8000;
    const std::vector<uint8_t> bank2 = make_bank(s2);
    BankSpec s2_short;
    s2_short.channels = 2;
    s2_short.samples = 1000;
    const std::vector<uint8_t> bank2s = make_bank(s2_short);
    BankSpec s1;
    s1.channels = 1;
    s1.samples = 1000;
    const std::vector<uint8_t> bank1 = make_bank(s1);
    auto mk = [](const char* name, int ch, int samples, std::shared_ptr<LoggedBytes> b) {
        return ClipAudio::deferred(name, LoadType::Streaming, ch, 44100, samples,
                                   [b](std::string*, double*) -> std::shared_ptr<Bytes> { return b; },
                                   Codec::PCM16);
    };
    auto b8a = std::make_shared<LoggedBytes>(bank8);
    auto b8b = std::make_shared<LoggedBytes>(bank8);
    auto b2a = std::make_shared<LoggedBytes>(bank2);
    auto b2b = std::make_shared<LoggedBytes>(bank2);
    auto b2c = std::make_shared<LoggedBytes>(bank2);
    auto b2s = std::make_shared<LoggedBytes>(bank2s);
    auto b1 = std::make_shared<LoggedBytes>(bank1);
    auto c8a = mk("8ch-a", 8, 8000, b8a);
    auto c8b = mk("8ch-b", 8, 8000, b8b);
    auto c2a = mk("2ch-a", 2, 8000, b2a);
    auto c2b = mk("2ch-b", 2, 8000, b2b);
    auto c2c = mk("2ch-c", 2, 8000, b2c);
    auto c2s = mk("2ch-short", 2, 1000, b2s);
    auto c1 = mk("1ch-short", 1, 1000, b1);
    ClipAudio::ReadTimes t8a, t8b, t2a, t2b, t2c, t2s, t1;
    c8a->read(&t8a, nullptr, 4096);  // ~32 KiB > 24 KiB: misses
    c2a->read(&t2a, nullptr, 4096);  // 16 KiB <= 24 KiB: MUST fit and prime! (8 KiB left)
    c8b->read(&t8b, nullptr, 4096);  // 8-ch again: MUST skip without reading
    c2b->read(&t2b, nullptr, 4096);  // 16 KiB > 8 KiB left: reads and misses
    c2c->read(&t2c, nullptr, 4096);  // stereo 4096 again: MUST skip without reading
    c2s->read(&t2s, nullptr, 4096);  // short stereo (1000 frames = 4,000 B <= 8,192 B): MUST fit! (4,192 B left)
    c1->read(&t1, nullptr, 4096);    // short mono (1000 frames = 2,000 B <= 4,192 B): MUST fit!
    check(t8a.no_room && t8a.read && !c8a->ready() &&
              c2a->ready() && c2a->primed() && c2a->read_ahead_bytes() == 16384 && !t2a.no_room &&
              t8b.no_room && !t8b.read && b8b->reads.empty() &&
              t2b.no_room && t2b.read && !c2b->ready() &&
              t2c.no_room && !t2c.read && b2c->reads.empty() &&
              c2s->ready() && c2s->primed() && c2s->read_ahead_bytes() == 4000 &&
              c1->ready() && c1->primed() && c1->read_ahead_bytes() == 2000,
          "R5: after 8-ch prime miss, stereo (16 KiB, primed=%d), short stereo (4000 B, primed=%d), and mono "
          "(2000 B, primed=%d) still prime; repeat 8-ch (%d) and repeat stereo (%d) skip without reading",
          int(c2a->primed()), int(c2s->primed()), int(c1->primed()), int(b8b->reads.empty()), int(b2c->reads.empty()));
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
}

void test_prime_mixed_codec_budgets() {
    // F2. Mixed-codec prime test: a stereo PCM16 miss must not skip stereo PCM8, stereo Vorbis, or unknown
    // clips that fit in the remaining prime budget, and a high-bitrate Vorbis miss must not skip a lower-bitrate
    // Vorbis clip that fits; same-width PCM16 still skips, and room <= 0 skips all codecs after a miss.
    BankSpec s16;
    s16.codec = Codec::PCM16;
    s16.channels = 2;
    s16.samples = 8000;
    const std::vector<uint8_t> bank16 = make_bank(s16);

    BankSpec s8;
    s8.codec = Codec::PCM8;
    s8.channels = 2;
    s8.samples = 8000;
    const std::vector<uint8_t> bank8 = make_bank(s8);

    // Low-bitrate quiet Vorbis (mean ~0.2 B/frame -> prime keep ~5 KiB) vs high-bitrate loud Vorbis (keep ~24 KiB).
    int64_t vq_samples = 0, vl_samples = 0;
    const std::vector<uint8_t> vbank_quiet = make_vorbis_bank(80000, 0, &vq_samples);
    const std::vector<uint8_t> vbank_loud = make_vorbis_bank(80000, 80000, &vl_samples);

    auto mk = [](const char* name, int ch, int64_t samples, std::shared_ptr<LoggedBytes> b, Codec c) {
        return ClipAudio::deferred(name, LoadType::Streaming, ch, 44100, samples,
                                   [b](std::string*, double*) -> std::shared_ptr<Bytes> { return b; }, c);
    };

    // Part A: Stereo PCM16 misses with 8 KiB left -> stereo PCM8 (8 KiB) fits and primes!
    // Repeat stereo PCM16 still skips without reading disk.
    {
        ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 24 * 1024);
        auto b16a = std::make_shared<LoggedBytes>(bank16);
        auto b16b = std::make_shared<LoggedBytes>(bank16);
        auto b16c = std::make_shared<LoggedBytes>(bank16);
        auto b8 = std::make_shared<LoggedBytes>(bank8);
        auto c16a = mk("p16a", 2, 8000, b16a, Codec::PCM16);
        auto c16b = mk("p16b", 2, 8000, b16b, Codec::PCM16);
        auto c16c = mk("p16c", 2, 8000, b16c, Codec::PCM16);
        auto c8 = mk("p8", 2, 8000, b8, Codec::PCM8);
        ClipAudio::ReadTimes t16a, t16b, t16c, t8;
        c16a->read(&t16a, nullptr, 4096);  // 16 KiB <= 24 KiB: primes (8 KiB left)
        c16b->read(&t16b, nullptr, 4096);  // 16 KiB > 8 KiB: reads and misses
        c16c->read(&t16c, nullptr, 4096);  // repeat stereo PCM16: skips without reading
        c8->read(&t8, nullptr, 4096);      // stereo PCM8 (8 KiB <= 8 KiB): MUST prime!
        check(c16a->primed() && t16b.no_room && t16b.read && t16c.no_room && !t16c.read && b16c->reads.empty() &&
                  c8->primed() && c8->read_ahead_bytes() == 8192 && !t8.no_room,
              "F2a: after stereo PCM16 miss (8 KiB left), stereo PCM8 primes (%llu B) while repeat PCM16 skips (%d)",
              (unsigned long long)c8->read_ahead_bytes(), int(b16c->reads.empty()));
    }
    // Part B: Stereo PCM16 misses with 8 KiB left -> high-bitrate Vorbis (~11 KiB) misses, low-bitrate Vorbis
    // (~5 KiB) primes, and unknown-codec (Codec::None) PCM8 (2000 B) still primes while room > 0.
    {
        ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 24 * 1024);
        auto b16a = std::make_shared<LoggedBytes>(bank16);
        auto b16b = std::make_shared<LoggedBytes>(bank16);
        auto bvl = std::make_shared<LoggedBytes>(vbank_loud);
        auto bvq = std::make_shared<LoggedBytes>(vbank_quiet);
        BankSpec s8s;
        s8s.codec = Codec::PCM8;
        s8s.channels = 2;
        s8s.samples = 1000;  // 2000 bytes
        auto b8u = std::make_shared<LoggedBytes>(make_bank(s8s));
        auto c16a = mk("p16a", 2, 8000, b16a, Codec::PCM16);
        auto c16b = mk("p16b", 2, 8000, b16b, Codec::PCM16);
        auto cvl = mk("vloud", 2, vl_samples, bvl, Codec::Vorbis);
        auto cvq = mk("vquiet", 2, vq_samples, bvq, Codec::Vorbis);
        auto cunk = mk("unk-pcm8", 2, 1000, b8u, Codec::None);
        ClipAudio::ReadTimes t16a, t16b, tvl, tvq, tunk;
        c16a->read(&t16a, nullptr, 4096);  // 16 KiB <= 28 KiB: primes (12 KiB left)
        c16b->read(&t16b, nullptr, 4096);  // 16 KiB > 12 KiB: misses
        cvl->read(&tvl, nullptr, 4096);    // loud Vorbis (~24 KiB > 12 KiB): reads and misses
        cvq->read(&tvq, nullptr, 4096);    // quiet Vorbis (~5 KiB <= 12 KiB): MUST prime!
        cunk->read(&tunk, nullptr, 4096);  // unknown codec (2000 B <= remaining ~7 KiB): MUST prime!
        check(c16a->primed() && t16b.no_room && tvl.no_room && tvl.read && cvq->primed() &&
                  cvq->read_ahead_bytes() > 0 && cunk->primed() && cunk->read_ahead_bytes() == 2000,
              "F2b: after stereo PCM16 and loud Vorbis misses, quiet Vorbis (%llu B) and unknown-codec PCM8 "
              "(%llu B) still prime",
              (unsigned long long)cvq->read_ahead_bytes(), (unsigned long long)cunk->read_ahead_bytes());
    }
    // Part C: When prime budget has 0 bytes left, a Vorbis clip skips without reading after a miss.
    {
        ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 16 * 1024);
        auto b16a = std::make_shared<LoggedBytes>(bank16);
        auto b16b = std::make_shared<LoggedBytes>(bank16);
        auto bvq = std::make_shared<LoggedBytes>(vbank_quiet);
        auto c16a = mk("p16a", 2, 8000, b16a, Codec::PCM16);
        auto c16b = mk("p16b", 2, 8000, b16b, Codec::PCM16);
        auto cvq = mk("vquiet", 2, vq_samples, bvq, Codec::Vorbis);
        ClipAudio::ReadTimes t16a, t16b, tvq;
        c16a->read(&t16a, nullptr, 4096);  // fills all 16 KiB -> room == 0
        c16b->read(&t16b, nullptr, 4096);  // misses -> any_miss = true
        cvq->read(&tvq, nullptr, 4096);    // room == 0 -> skips without reading disk
        check(c16a->primed() && t16b.no_room && tvq.no_room && !tvq.read && bvq->reads.empty(),
              "F2c: with 0 bytes of prime room left, Vorbis skips without reading after a miss (reads=%llu)",
              (unsigned long long)bvq->reads.size());
    }
    // Part D: Padded PCM bank (2,048 stereo PCM16 frames + 32 B trailing padding) must compute its keep and
    // recorded miss from the fixed PCM frame width (8,192 B), not the padded bank size (8,224 B):
    // (1) with 8,192 B left it primes directly (keeping 8,192 B with start_cached true);
    // (2) after missing with 8,191 B left, freeing 16 B to reach 8,207 B (< 8,224 B) lets an unpadded
    //     2,048-frame clip prime instead of being skipped.
    {
        BankSpec padded_spec;
        padded_spec.codec = Codec::PCM16;
        padded_spec.channels = 2;
        padded_spec.samples = 2048;
        padded_spec.tail_padding = 32;  // data_size = 8224, PCM frames = 8192 B
        const std::vector<uint8_t> padded_bank = make_bank(padded_spec);

        BankSpec unpadded_spec;
        unpadded_spec.codec = Codec::PCM16;
        unpadded_spec.channels = 2;
        unpadded_spec.samples = 2048;
        const std::vector<uint8_t> unpadded_bank = make_bank(unpadded_spec);

        // (1) Exactly 8,192 B prime room: padded bank fits (8,192 B) and reports start_cached(0, 4096).
        ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 8192);
        auto bpad = std::make_shared<LoggedBytes>(padded_bank);
        auto cpad = mk("padded-2048", 2, 2048, bpad, Codec::PCM16);
        ClipAudio::ReadTimes tpad;
        cpad->read(&tpad, nullptr, 4096);
        const bool pad_ok = cpad->primed() && !tpad.no_room && cpad->read_ahead_bytes() == 8192 &&
                            cpad->start_cached(0, 4096);
        cpad.reset();  // frees 8,192 B back to prime budget

        // (2) 8,191 B room: padded bank misses (must record 8,192 B miss, not 8,224 B); then freeing a tiny
        //     primed clip brings room to 8,207 B and an unpadded 2,048-frame bank must NOT be skipped.
        BankSpec tiny_spec;
        tiny_spec.codec = Codec::PCM8;
        tiny_spec.channels = 1;
        tiny_spec.samples = 16;  // 16 B
        const std::vector<uint8_t> tiny_bank = make_bank(tiny_spec);
        ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 8192 + 15);
        auto btiny = std::make_shared<LoggedBytes>(tiny_bank);
        auto ctiny = mk("tiny-16", 1, 16, btiny, Codec::PCM8);
        ClipAudio::ReadTimes ttiny;
        ctiny->read(&ttiny, nullptr, 4096);  // takes 16 B -> 8,191 B room left
        auto bpad2 = std::make_shared<LoggedBytes>(padded_bank);
        auto cpad2 = mk("padded-miss", 2, 2048, bpad2, Codec::PCM16);
        ClipAudio::ReadTimes tpad2;
        cpad2->read(&tpad2, nullptr, 4096);  // 8,192 > 8,191: misses, records 8,192 B
        ctiny.reset();                       // frees 16 B -> 8,207 B (>= 8,192 B, < 8,224 B) room left
        auto bunpad = std::make_shared<LoggedBytes>(unpadded_bank);
        auto cunpad = mk("unpadded-2048", 2, 2048, bunpad, Codec::PCM16);
        ClipAudio::ReadTimes tunpad;
        cunpad->read(&tunpad, nullptr, 4096);  // 8,192 <= 8,207: MUST prime!
        check(pad_ok && ctiny == nullptr && tpad2.no_room && tpad2.read && !cpad2->ready() &&
                  cunpad->primed() && !tunpad.no_room && cunpad->read_ahead_bytes() == 8192,
              "F2d: padded stereo PCM16 (2048 frames + 32 B pad) fits 8192 B (%d) and misses as 8192 B so "
              "unpadded 2048-frame clip primes when 8207 B remain (primed=%d, bytes=%llu)",
              int(pad_ok), int(cunpad->primed()), (unsigned long long)cunpad->read_ahead_bytes());
    }
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
}

void test_primed_sfx_upgrade_and_ring_threshold() {
    // F5c/F5d. Primed short Streaming SFX upgrades on first play; 3 s ring low() threshold capped at 0.5 s.
    BankSpec ps;
    ps.samples = 10000;  // 40 KiB stereo PCM16 (> 16 KiB prime, <= 64 KiB read-ahead cap)
    auto pbytes = std::make_shared<LoggedBytes>(make_bank(ps));
    ClipAudio::set_read_ahead(64 * 1024, 8 << 20, 4 << 20);
    auto pclip = ClipAudio::deferred(
        "primed-upgrade-sfx", LoadType::Streaming, 2, 44100, ps.samples,
        [pbytes](std::string*, double*) -> std::shared_ptr<Bytes> { return pbytes; }, Codec::PCM16);

    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.block = 1024;
    cfg.stream_buffer_ms = 3000;
    Mixer mixer(cfg);
    std::atomic<int> fast_opens{0};
    mixer.set_open_hook([&](const OpenTimes& o) {
        if (o.clip == pclip.get() && !o.clip_read &&
            (o.opener == OpenTimes::Opener::Main || o.opener == OpenTimes::Opener::MemWorker))
            fast_opens++;
    });
    mixer.prime_clip(pclip);
    wait_for([&] { return pclip->ready(); });
    const bool primed_partial = pclip->primed() && !pclip->fully_cached() && pclip->needs_play_upgrade();
    auto read_count = [&]() {
        std::lock_guard<std::mutex> lock(pbytes->mutex);
        return pbytes->reads.size();
    };
    Source s;
    s.clip = pclip;
    mixer.play(s);
    std::vector<float> render_buf(1024 * 2);
    wait_for([&] {
        mixer.render(render_buf.data(), 1024);
        return pclip->fully_cached();
    });
    const bool upgraded = pclip->fully_cached() && pclip->mixer_decodable() && pclip->primed();
    // Wait for the first stream to finish or settle before measuring reads on the 2nd play.
    mixer.stop(s);
    for (int i = 0; i < 4; i++) mixer.render(render_buf.data(), 1024);
    mixer.collect();
    const size_t reads_before_second = read_count();
    mixer.play(s);
    const bool opened_immediately = s.stream && s.stream->opened() && !s.stream->streamer_filled();
    wait_for([&] {
        mixer.render(render_buf.data(), 1024);
        return fast_opens.load() >= 1;
    });
    for (int i = 0; i < 12; i++) mixer.render(render_buf.data(), 1024);
    const size_t reads_after_second = read_count();
    mixer.stop(s);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    check(primed_partial && upgraded && opened_immediately && fast_opens.load() >= 1 &&
              reads_after_second == reads_before_second,
          "F5c: primed 40 KiB Streaming SFX upgrades on first play -> fast-opens immediately on 2nd play with 0 extra reads "
          "(partial=%d, upgraded=%d, immediate=%d, fast_opens=%d, extra_reads=%llu)",
          int(primed_partial), int(upgraded), int(opened_immediately), fast_opens.load(),
          (unsigned long long)(reads_after_second - reads_before_second));

    // F5d: 3 s ring (132300 frames at 44100 Hz) with 1.0 s (44100 frames) buffered must NOT report low().
    BankSpec ls;
    ls.samples = 44100 * 4;
    std::string err;
    auto lclip = ClipAudio::load("long-3s-ring", std::make_shared<LoggedBytes>(make_bank(ls)), LoadType::Streaming, &err);
    auto dec = lclip->open(0);
    Stream st(lclip, std::move(dec), 44100 * 3, true);
    st.fill(44100);  // 1.0 s buffered (< 1.5 s half-ring, >= 0.5 s low-water cap)
    const bool not_low_at_1s = !st.low();
    std::vector<float> drain(size_t(30000) * 2);
    st.read(drain.data(), 30000);  // 14100 frames (~0.32 s) left (< 0.5 s)
    const bool low_at_032s = st.low();
    check(not_low_at_1s && low_at_032s,
          "F5d: 3 s ring low() threshold capped at 0.5 s (not_low_at_1s=%d, low_at_032s=%d)",
          int(not_low_at_1s), int(low_at_032s));
}

void test_primed_sfx_upgrade_during_fill() {
    // F5e. Upgrading a primed clip while an existing stream is mid-fill and the mixer is rendering must not
    // switch that existing stream's producer to the mixer thread.
    struct BarrierBytes : Bytes {
        std::vector<uint8_t> data;
        std::thread::id mixer_tid;
        std::atomic<int> mixer_reads{0};
        std::atomic<bool> block_tail{false};
        TestGate tail_gate;
        uint64_t tail_threshold = 0;

        explicit BarrierBytes(std::vector<uint8_t> d, std::thread::id mtid, uint64_t thresh)
            : data(std::move(d)), mixer_tid(mtid), tail_threshold(thresh) {}
        uint64_t size() const override { return data.size(); }
        bool in_memory() const override { return false; }
        bool read(uint64_t offset, void* dst, size_t n) override {
            if (std::this_thread::get_id() == mixer_tid) mixer_reads.fetch_add(1, std::memory_order_relaxed);
            if (block_tail.load(std::memory_order_acquire) && offset + n > tail_threshold) {
                tail_gate.arrive_and_wait();
            }
            if (offset + n > data.size()) return false;
            std::memcpy(dst, data.data() + offset, n);
            return true;
        }
    };

    BankSpec bs;
    bs.samples = 16000;  // 64 KiB stereo PCM16 (> 16 KiB prime, <= 128 KiB cap)
    std::vector<int16_t> pcm;
    auto raw = make_bank(bs, &pcm);
    auto bbytes = std::make_shared<BarrierBytes>(raw, std::this_thread::get_id(), 0x3c + 8 + 4096 * 4);
    ClipAudio::set_read_ahead(128 * 1024, 8 << 20, 4 << 20);
    auto bclip = ClipAudio::deferred(
        "barrier-upgrade-sfx", LoadType::Streaming, 2, 44100, bs.samples,
        [bbytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bbytes; }, Codec::PCM16);

    // Prime first (keeps only 4096 frames = 16 KiB in HeadBytes).
    const bool primed_ok = bclip->read(nullptr, nullptr, 4096);
    const bool partial = primed_ok && !bclip->fully_cached() && bclip->needs_play_upgrade();

    // Arm the tail barrier for the streamer's fill of the old stream BEFORE starting playback.
    // Claim the upgrade first so loader_ cannot beat streamer_ into the tail barrier on fast
    // schedulers; once streamer_ is parked inside the barrier loop, perform the upgrade directly
    // and verify that mixer.render() on this thread NEVER touches BarrierBytes.
    const bool claimed = bclip->claim_upgrade();
    bbytes->block_tail.store(true, std::memory_order_release);
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.block = 1024;
    cfg.stream_buffer_ms = 500;
    Mixer mixer(cfg);
    Source s;
    s.clip = bclip;
    mixer.play(s);
    // Wait until the streamer's fill of the old stream hits the tail read barrier.
    bbytes->tail_gate.wait_hit();
    // Unblock future tail reads (the streamer is already parked inside the barrier loop) and
    // upgrade the clip while the old stream is still stalled mid-fill.
    bbytes->block_tail.store(false, std::memory_order_release);
    const bool up_call = claimed && bclip->upgrade_read_ahead();
    const bool up_ok = up_call && bclip->fully_cached() && bclip->mixer_decodable();
    // Reset mixer_reads right before calling mixer.render() on this thread.
    bbytes->mixer_reads.store(0, std::memory_order_release);
    // Render many blocks on the mixer thread while the old stream is still stalled in the streamer!
    // If Stream::streamer_filled() flipped dynamically to false, mix_voice() would call st.fill() on the
    // mixer thread, racing with streamer_main() and reading from BarrierBytes on mixer_tid.
    std::vector<float> buf(1024 * 2);
    for (int i = 0; i < 20; i++) mixer.render(buf.data(), 1024);
    const bool old_still_streamer = s.stream && s.stream->streamer_filled();
    const int mixer_reads_during_stall = bbytes->mixer_reads.load(std::memory_order_relaxed);
    // Release the streamer barrier and finish rendering cleanly.
    bbytes->tail_gate.release();
    wait_for([&] { return s.stream->available() >= 1024 || s.stream->producer_done(); });
    for (int i = 0; i < 20; i++) mixer.render(buf.data(), 1024);
    const int mixer_reads_total = bbytes->mixer_reads.load(std::memory_order_relaxed);
    // A new stream opened now must capture the upgraded snapshot (mixer_decodable -> !streamer_filled).
    Source s2;
    s2.clip = bclip;
    mixer.play(s2);
    wait_for([&] { return s2.stream && s2.stream->opened(); });
    const bool new_is_mixer_decodable = s2.stream && !s2.stream->streamer_filled();
    mixer.stop(s);
    mixer.stop(s2);
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    check(partial && up_ok && old_still_streamer && mixer_reads_during_stall == 0 && mixer_reads_total == 0 &&
              new_is_mixer_decodable,
          "F5e: upgrading clip during active streamer fill keeps old stream on streamer with 0 mixer-thread reads "
          "(partial=%d, up=%d, old_streamer=%d, mixer_reads=%d/%d, new_mixer=%d)",
          int(partial), int(up_ok), int(old_still_streamer), mixer_reads_during_stall, mixer_reads_total,
          int(new_is_mixer_decodable));
}

void test_primed_sfx_upgrade_failure_backoff() {
    // F5f. Failed upgrades (budget rejection + transient read failure) clear their claim so later plays retry
    // and read-ahead accounting balances across old-decoder survival, rollback, and destruction.
    struct FlakyBytes : Bytes {
        std::vector<uint8_t> data;
        std::atomic<bool> fail_tail{false};
        uint64_t tail_threshold = 0;

        FlakyBytes(std::vector<uint8_t> d, uint64_t thresh) : data(std::move(d)), tail_threshold(thresh) {}
        uint64_t size() const override { return data.size(); }
        bool in_memory() const override { return false; }
        bool read(uint64_t offset, void* dst, size_t n) override {
            if (fail_tail.load(std::memory_order_acquire) && offset + n > tail_threshold) return false;
            if (offset + n > data.size()) return false;
            std::memcpy(dst, data.data() + offset, n);
            return true;
        }
    };

    const uint64_t used_before = ClipAudio::read_ahead_used();
    const uint64_t primed_before = ClipAudio::read_ahead_primed();
    BankSpec fs;
    fs.samples = 10000;  // 40 KiB stereo PCM16
    auto fbytes = std::make_shared<FlakyBytes>(make_bank(fs), 0x3c + 8 + 4096 * 4);
    // Tight budget: enough for 16 KiB prime, NOT enough for simultaneous 16 KiB + 40 KiB upgrade.
    ClipAudio::set_read_ahead(64 * 1024, used_before + 32 * 1024, used_before + 32 * 1024);
    auto fclip = ClipAudio::deferred(
        "retry-upgrade-sfx", LoadType::Streaming, 2, 44100, fs.samples,
        [fbytes](std::string*, double*) -> std::shared_ptr<Bytes> { return fbytes; }, Codec::PCM16);
    const bool primed_ok = fclip->read(nullptr, nullptr, 4096);
    const uint64_t primed_bytes = fclip->read_ahead_bytes();
    const uint64_t used_after_prime = ClipAudio::read_ahead_used();
    const uint64_t primed_after_prime = ClipAudio::read_ahead_primed();
    // While budget is too tight, needs_play_upgrade() is false and direct upgrade_read_ahead() fails cleanly.
    const bool no_room_before = !fclip->needs_play_upgrade();
    const bool claim1 = fclip->claim_upgrade();
    const bool fail_budget = !fclip->upgrade_read_ahead();
    const uint64_t used_after_budget_fail = ClipAudio::read_ahead_used();

    // Raise budget, but inject a transient read failure on the tail.
    ClipAudio::set_read_ahead(64 * 1024, used_before + 512 * 1024, used_before + 256 * 1024);
    const bool retryable_after_budget = fclip->needs_play_upgrade();
    fbytes->fail_tail.store(true, std::memory_order_release);
    const bool claim2 = fclip->claim_upgrade();
    const bool fail_io = !fclip->upgrade_read_ahead();
    const uint64_t used_after_io_fail = ClipAudio::read_ahead_used();
    // Immediately after an I/O failure, backoff suppresses instant re-queuing; after 120 ms it becomes eligible again.
    const bool backed_off = !fclip->needs_play_upgrade();
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    fbytes->fail_tail.store(false, std::memory_order_release);
    const bool retryable_after_backoff = fclip->needs_play_upgrade();

    // Hold an old decoder open across the upgrade swap to verify dual-reservation accounting and refund on close.
    bool old_dec_mixer = true;
    auto old_dec = fclip->open(0, &old_dec_mixer);
    const bool claim3 = fclip->claim_upgrade();
    const bool up_ok = fclip->upgrade_read_ahead();
    const uint64_t upgraded_bytes = fclip->read_ahead_bytes();
    const uint64_t used_while_old_lives = ClipAudio::read_ahead_used();
    const uint64_t primed_while_old_lives = ClipAudio::read_ahead_primed();
    old_dec.reset();  // old HeadBytes destructor refunds primed_bytes from both used and primed
    const uint64_t used_after_old_dies = ClipAudio::read_ahead_used();
    const uint64_t primed_after_old_dies = ClipAudio::read_ahead_primed();
    bool new_dec_mixer = false;
    auto new_dec = fclip->open(0, &new_dec_mixer);
    new_dec.reset();
    fclip.reset();  // upgraded HeadBytes destructor refunds upgraded_bytes
    const uint64_t used_after_clip_dies = ClipAudio::read_ahead_used();
    const uint64_t primed_after_clip_dies = ClipAudio::read_ahead_primed();
    ClipAudio::set_read_ahead(32 * 1024, 8 << 20);

    check(primed_ok && primed_bytes == 16384 && no_room_before && claim1 && fail_budget &&
              used_after_budget_fail == used_after_prime && retryable_after_budget && claim2 && fail_io &&
              used_after_io_fail == used_after_prime && backed_off && retryable_after_backoff &&
              !old_dec_mixer && claim3 && up_ok && upgraded_bytes == 40000 && new_dec_mixer &&
              used_while_old_lives == used_before + primed_bytes + upgraded_bytes &&
              primed_while_old_lives == primed_after_prime &&
              used_after_old_dies == used_before + upgraded_bytes &&
              primed_after_old_dies == primed_before &&
              used_after_clip_dies == used_before && primed_after_clip_dies == primed_before,
          "F5f: failed upgrade retries with backoff and read-ahead accounting balances "
          "(primed=%d/%llu, budget=%d/%d/%d, io=%d/%d/%d/%d, up=%d, dec=%d/%d, acct=%llu/%llu/%llu/%llu)",
          int(primed_ok), (unsigned long long)primed_bytes, int(no_room_before), int(fail_budget),
          int(retryable_after_budget), int(fail_io), int(backed_off), int(retryable_after_backoff),
          int(used_after_io_fail == used_after_prime), int(up_ok), int(old_dec_mixer), int(new_dec_mixer),
          (unsigned long long)(used_while_old_lives - used_before),
          (unsigned long long)(used_after_old_dies - used_before),
          (unsigned long long)(used_after_clip_dies - used_before),
          (unsigned long long)(primed_after_clip_dies - primed_before));
}

}  // namespace

int main() {
    run_case("prime_tests", prime_tests);
    run_case("prime_review_tests", prime_review_tests);
    run_case("test_prime_shared_budget_short_circuit", test_prime_shared_budget_short_circuit);
    run_case("test_prime_smaller_clip_fits_after_large_miss", test_prime_smaller_clip_fits_after_large_miss);
    run_case("test_prime_mixed_codec_budgets", test_prime_mixed_codec_budgets);
    run_case("test_primed_sfx_upgrade_and_ring_threshold", test_primed_sfx_upgrade_and_ring_threshold);
    run_case("test_primed_sfx_upgrade_during_fill", test_primed_sfx_upgrade_during_fill);
    run_case("test_primed_sfx_upgrade_failure_backoff", test_primed_sfx_upgrade_failure_backoff);
    return finish_suite("audio_mixer_priming");
}
