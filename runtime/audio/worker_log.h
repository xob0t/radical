// Log lines from the audio engine's worker threads (the mixer's loader and streamer) never wait.
//
// A log call may wait for room in the log's queue, or for a direct write to the card; on those threads
// that would hold a read a voice waits for, behind a speculative read's error (a prime of a clip whose
// resource is missing). Code that runs there and on the main thread too (a clip's read, a decoder's
// open, the Vorbis setup's rebuild) logs through AUDIO_LOG, which takes the *_NOWAIT path on a worker
// thread: the line is dropped, and counted (core/log.h), rather than waited for.
#pragma once

#include <cstddef>
#include <thread>

#include "core/log.h"

namespace radical::audio {

// Marks the calling thread as an audio worker for the lifetime of this scope. Any thread.
class WorkerThreadLogs {
public:
    WorkerThreadLogs();
    ~WorkerThreadLogs();
    WorkerThreadLogs(const WorkerThreadLogs&) = delete;
    WorkerThreadLogs& operator=(const WorkerThreadLogs&) = delete;

private:
    std::thread::id id_;
};

// The calling thread is marked as an audio worker. Any thread.
bool on_worker_thread();
// Number of live threads currently marked (tests).
size_t worker_thread_count();

}  // namespace radical::audio

#define AUDIO_LOG(level, ...)                                                                   \
    (::radical::audio::on_worker_thread()                                                       \
         ? ::radical::logf_nowait(::radical::LogLevel::level, "audio", __VA_ARGS__)            \
         : ::radical::logf(::radical::LogLevel::level, "audio", __VA_ARGS__))
