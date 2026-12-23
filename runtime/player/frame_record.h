// The per-frame record's file (frames.tsv; player/stats.h says what its columns hold): a header
// naming the columns, then one tab-separated row a frame, written while the run goes rather than
// at its end. Rows are buffered and written in chunks, each flushed, so a crash loses at most the
// chunk in progress. The record stops at a row limit, and on the first write error; both are
// reported (truncated(), error()), never passed over. Pure stdio, no engine state, so the unit test
// (tests/core/frame_record_test.cpp) runs it on its own.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "core/cond_var.h"
#include "core/native_thread.h"
#include "core/mutex.h"

namespace radical::player {

class FrameRecord {
public:
    struct Options {
        size_t chunk_rows = 120;     // rows a chunk: written and flushed together (2 s at 60 fps)
        size_t max_rows = 1000000;   // rows the record holds at most (about 4.6 hours at 60 fps)
        bool async = false;          // offload chunk fwrite/fflush onto a writer thread (keeps game frames off disk)
        size_t max_queued_chunks = 16;  // cap queued chunks when async so a stalled disk cannot grow memory unboundedly
    };
    // Where the bytes go: false on a write error. The default sink is the file open() opened.
    using Sink = std::function<bool(const char* data, size_t size)>;

    FrameRecord() = default;
    ~FrameRecord();
    FrameRecord(const FrameRecord&) = delete;
    FrameRecord& operator=(const FrameRecord&) = delete;

    // Creates the file and writes the header at once (flushed). False, with error() set, if the
    // file can't be created or written. sink, if given, takes the bytes instead of a file.
    bool open(const std::string& path, const std::vector<std::string>& columns, const Options& options,
              Sink sink = nullptr);
    // What add() did with a row.
    enum class Add {
        Ok,         // buffered (and the chunk written, when it filled)
        Truncated,  // the row limit was reached with this row: it and every later one are dropped
        Failed,     // a write failed (error() says how): this chunk and every later row are lost
        Off,        // not recording: not open, or truncated or failed earlier
    };
    // One row of columns().size() values; counts are written as integers, the rest with two
    // decimals.
    Add add(const float* values, size_t count);
    // Flushes any buffered rows out to the file (or async writer queue). When wait is true in
    // async mode, blocks until queued chunks have been written and fflush'd. Safe to call from
    // another thread (e.g. a platform power-suspend callback) while add() runs on the game thread.
    bool flush(bool wait = false);
    // Writes what is buffered and closes the file. False if any write failed.
    bool close();

    bool recording() const { return open_ && !failed_ && !truncated_; }
    bool is_open() const { return open_; }
    size_t rows_written() const { return written_; }  // rows in the file (flushed)
    size_t rows_dropped() const { return dropped_; }  // rows past the limit or after a failure
    bool truncated() const { return truncated_; }
    bool failed() const { return failed_; }
    const std::string& error() const { return error_; }
    const std::string& path() const { return path_; }
    size_t columns() const { return columns_; }

private:
    struct Chunk {
        std::string bytes;
        size_t rows = 0;
    };
    bool write(const std::string& bytes);
    bool flush_chunk_locked();
    void writer_loop();
    void stop_writer();

    mutable platform::Mutex buf_mu_;  // lock order: buf_mu_ before mu_
    std::FILE* file_ = nullptr;
    Sink sink_;
    std::string path_, buffer_, error_;
    Options options_;
    size_t columns_ = 0, buffered_ = 0, written_ = 0, dropped_ = 0;
    bool open_ = false, truncated_ = false, failed_ = false;
    bool async_active_ = false;
    platform::Mutex mu_;
    platform::CondVar cv_;
    platform::CondVar cv_drained_;
    std::deque<Chunk> queue_;
    bool stop_ = false;
    bool writer_busy_ = false;
    bool writer_failed_ = false;
    std::atomic<bool> writer_failed_flag_{false};
    std::string writer_error_;
    size_t writer_written_ = 0, writer_dropped_ = 0;
    platform::NativeThread writer_;
};

}  // namespace radical::player
