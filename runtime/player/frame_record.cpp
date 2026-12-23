#include "player/frame_record.h"

#include <cerrno>
#include <cstring>
#include <utility>
#include "core/mutex.h"

namespace radical::player {

FrameRecord::~FrameRecord() { close(); }

bool FrameRecord::write(const std::string& bytes) {
    if (bytes.empty()) return true;
    bool ok;
    if (sink_) {
        ok = sink_(bytes.data(), bytes.size());
        if (!ok) error_ = "write failed";
    } else {
        errno = 0;
        ok = std::fwrite(bytes.data(), 1, bytes.size(), file_) == bytes.size() && std::fflush(file_) == 0;
        if (!ok) error_ = std::string("write failed: ") + (errno ? std::strerror(errno) : "short write");
    }
    if (!ok) failed_ = true;
    return ok;
}

void FrameRecord::writer_loop() {
    for (;;) {
        Chunk chunk;
        {
            std::unique_lock<platform::Mutex> lock(mu_);
            cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) {
                if (stop_) {
                    cv_drained_.notify_all();
                    return;
                }
                continue;
            }
            chunk = std::move(queue_.front());
            queue_.pop_front();
            writer_busy_ = true;
        }
        if (writer_failed_flag_.load(std::memory_order_acquire)) {
            std::lock_guard<platform::Mutex> lock(mu_);
            writer_dropped_ += chunk.rows;
            writer_busy_ = false;
            if (queue_.empty()) cv_drained_.notify_all();
            continue;
        }
        bool ok = false;
        std::string err;
        if (sink_) {
            ok = sink_(chunk.bytes.data(), chunk.bytes.size());
            if (!ok) err = "write failed";
        } else {
            errno = 0;
            ok = std::fwrite(chunk.bytes.data(), 1, chunk.bytes.size(), file_) == chunk.bytes.size() &&
                 std::fflush(file_) == 0;
            if (!ok) err = std::string("write failed: ") + (errno ? std::strerror(errno) : "short write");
        }
        std::lock_guard<platform::Mutex> lock(mu_);
        if (ok) {
            writer_written_ += chunk.rows;
        } else {
            writer_failed_ = true;
            writer_failed_flag_.store(true, std::memory_order_release);
            writer_error_ = std::move(err);
            writer_dropped_ += chunk.rows;
        }
        writer_busy_ = false;
        if (queue_.empty() || writer_failed_) cv_drained_.notify_all();
    }
}

void FrameRecord::stop_writer() {
    if (!async_active_) return;
    {
        std::lock_guard<platform::Mutex> lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    cv_drained_.notify_all();
    writer_.join();
    async_active_ = false;
    written_ = writer_written_;
    dropped_ += writer_dropped_;
    if (writer_failed_ && !failed_) {
        failed_ = true;
        error_ = writer_error_;
    }
    queue_.clear();
    stop_ = false;
    writer_busy_ = false;
    writer_failed_ = false;
    writer_failed_flag_.store(false, std::memory_order_relaxed);
    writer_error_.clear();
    writer_written_ = 0;
    writer_dropped_ = 0;
}

bool FrameRecord::open(const std::string& path, const std::vector<std::string>& columns, const Options& options, Sink sink) {
    close();
    std::lock_guard<platform::Mutex> buf_lock(buf_mu_);
    buffer_.clear();
    error_.clear();
    buffered_ = written_ = dropped_ = 0;
    truncated_ = failed_ = false;
    path_ = path;
    options_ = options;
    if (options_.chunk_rows == 0) options_.chunk_rows = 1;
    if (options_.max_queued_chunks == 0) options_.max_queued_chunks = 1;
    columns_ = columns.size();
    sink_ = std::move(sink);
    if (!sink_) {
        errno = 0;
        file_ = std::fopen(path.c_str(), "wb");
        if (!file_) {
            error_ = std::string("cannot create it: ") + (errno ? std::strerror(errno) : "fopen failed");
            failed_ = true;
            return false;
        }
        // Avoid tiny 1 KiB newlib stdio writes (many syscalls per chunk on Vita ux0:).
        std::setvbuf(file_, nullptr, _IOFBF, 64 * 1024);
    }
    open_ = true;
    std::string header;
    for (const std::string& c : columns) header += (header.empty() ? "" : "\t") + c;
    header += '\n';
    if (!write(header)) return false;
    if (options_.async) {
        stop_ = false;
        writer_busy_ = false;
        writer_failed_ = false;
        writer_failed_flag_.store(false, std::memory_order_relaxed);
        writer_error_.clear();
        writer_written_ = 0;
        writer_dropped_ = 0;
        queue_.clear();
        async_active_ = writer_.start("radical_frames", [this] { writer_loop(); }, 64 * 1024,
                                      platform::NativeThread::Priority::Low);
    }
    return true;
}

bool FrameRecord::flush_chunk_locked() {
    if (!buffered_) return true;
    const size_t rows = buffered_;
    buffered_ = 0;
    if (async_active_) {
        std::string bytes;
        bytes.swap(buffer_);
        {
            std::lock_guard<platform::Mutex> lock(mu_);
            if (writer_failed_) {
                failed_ = true;
                error_ = writer_error_;
                dropped_ += rows;
                return false;
            }
            if (queue_.size() >= options_.max_queued_chunks) {
                failed_ = true;
                error_ = "writer queue full";
                dropped_ += rows;
                return false;
            }
            queue_.push_back({std::move(bytes), rows});
        }
        cv_.notify_one();
        written_ += rows;  // rows accepted; close() reconciles exact writer_written_/writer_dropped_
        return true;
    }
    if (!write(buffer_)) {
        dropped_ += rows;
        buffer_.clear();
        return false;
    }
    buffer_.clear();
    written_ += rows;
    return true;
}

bool FrameRecord::flush(bool wait) {
    bool is_async = false;
    {
        std::lock_guard<platform::Mutex> buf_lock(buf_mu_);
        if (!open_) return !failed_;
        if (failed_) return false;
        if (!flush_chunk_locked()) return false;
        is_async = async_active_;
    }
    if (wait && is_async) {
        std::unique_lock<platform::Mutex> lock(mu_);
        cv_drained_.wait(lock, [&] { return (queue_.empty() && !writer_busy_) || stop_ || writer_failed_; });
        return !writer_failed_;
    }
    return true;
}

FrameRecord::Add FrameRecord::add(const float* values, size_t count) {
    std::string line;
    size_t cols = 0;
    {
        std::lock_guard<platform::Mutex> buf_lock(buf_mu_);
        if (async_active_ && open_ && !failed_ && writer_failed_flag_.load(std::memory_order_acquire)) {
            std::lock_guard<platform::Mutex> lock(mu_);
            if (writer_failed_) {
                failed_ = true;
                error_ = writer_error_;
                dropped_ += buffered_ + 1;  // buffered rows plus this row
                buffered_ = 0;
                buffer_.clear();
                return Add::Failed;
            }
        }
        if (!recording()) {
            if (open_) dropped_++;
            return Add::Off;
        }
        if (written_ + buffered_ >= options_.max_rows) {
            truncated_ = true;
            dropped_++;
            flush_chunk_locked();
            return failed_ ? Add::Failed : Add::Truncated;
        }
        cols = columns_;
    }
    line.reserve(cols * 8 + 2);
    char buf[32];
    for (size_t c = 0; c < cols; c++) {
        const float v = c < count ? values[c] : 0.0f;
        // Counts as integers, times and sizes with two decimals.
        if (v == float(int64_t(v)) && v < 1e9f && v > -1e9f) std::snprintf(buf, sizeof buf, "%lld", (long long)v);
        else std::snprintf(buf, sizeof buf, "%.2f", double(v));
        if (c) line += '\t';
        line += buf;
    }
    line += '\n';

    std::lock_guard<platform::Mutex> buf_lock(buf_mu_);
    if (!recording()) {
        if (open_) dropped_++;
        return Add::Off;
    }
    if (written_ + buffered_ >= options_.max_rows) {
        truncated_ = true;
        dropped_++;
        flush_chunk_locked();
        return failed_ ? Add::Failed : Add::Truncated;
    }
    buffer_ += line;
    buffered_++;
    if (buffered_ >= options_.chunk_rows && !flush_chunk_locked()) return Add::Failed;
    return Add::Ok;
}

bool FrameRecord::close() {
    bool was_async = false;
    {
        std::lock_guard<platform::Mutex> buf_lock(buf_mu_);
        if (!open_) return !failed_;
        if (!failed_) flush_chunk_locked();
        else dropped_ += buffered_;
        buffered_ = 0;
        buffer_.clear();
        was_async = async_active_;
        open_ = false;
    }
    if (was_async) {
        stop_writer();
    }
    std::lock_guard<platform::Mutex> buf_lock(buf_mu_);
    if (file_) {
        if (std::fclose(file_) != 0 && !failed_) {
            failed_ = true;
            error_ = "close failed";
        }
        file_ = nullptr;
    }
    return !failed_;
}

}  // namespace radical::player
