#include "player/frame_record.h"

#include <cerrno>
#include <cstring>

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

bool FrameRecord::open(const std::string& path, const std::vector<std::string>& columns, const Options& options, Sink sink) {
    close();
    buffer_.clear();
    error_.clear();
    buffered_ = written_ = dropped_ = 0;
    truncated_ = failed_ = false;
    path_ = path;
    options_ = options;
    if (options_.chunk_rows == 0) options_.chunk_rows = 1;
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
    }
    open_ = true;
    std::string header;
    for (const std::string& c : columns) header += (header.empty() ? "" : "\t") + c;
    header += '\n';
    return write(header);
}

bool FrameRecord::flush_chunk() {
    if (!buffered_) return true;
    const size_t rows = buffered_;
    buffered_ = 0;
    if (!write(buffer_)) {
        dropped_ += rows;
        buffer_.clear();
        return false;
    }
    buffer_.clear();
    written_ += rows;
    return true;
}

FrameRecord::Add FrameRecord::add(const float* values, size_t count) {
    if (!recording()) {
        if (open_) dropped_++;
        return Add::Off;
    }
    if (written_ + buffered_ >= options_.max_rows) {
        truncated_ = true;
        dropped_++;
        flush_chunk();
        return failed_ ? Add::Failed : Add::Truncated;
    }
    char buf[32];
    for (size_t c = 0; c < columns_; c++) {
        const float v = c < count ? values[c] : 0.0f;
        // Counts as integers, times and sizes with two decimals.
        if (v == float(int64_t(v)) && v < 1e9f && v > -1e9f) std::snprintf(buf, sizeof buf, "%lld", (long long)v);
        else std::snprintf(buf, sizeof buf, "%.2f", double(v));
        if (c) buffer_ += '\t';
        buffer_ += buf;
    }
    buffer_ += '\n';
    buffered_++;
    if (buffered_ >= options_.chunk_rows && !flush_chunk()) return Add::Failed;
    return Add::Ok;
}

bool FrameRecord::close() {
    if (!open_) return !failed_;
    if (!failed_) flush_chunk();
    else dropped_ += buffered_;
    buffered_ = 0;
    if (file_) {
        if (std::fclose(file_) != 0 && !failed_) {
            failed_ = true;
            error_ = "close failed";
        }
        file_ = nullptr;
    }
    open_ = false;
    return !failed_;
}

}  // namespace radical::player
