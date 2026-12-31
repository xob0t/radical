// The run's distinct managed exceptions, for the log and the icall report (managed::exceptions()).
//
// An exception is the same as an earlier one when it left the same managed method with the same type, message and
// managed stack. The method tells apart exceptions dn2cpp reports without a stack (every NullReferenceException of a
// run would otherwise merge into the first), and it leaves out the entry point's context: a failing OnAfterDeserialize
// over 10,000 assets is one record, not one per asset file and path id. The first occurrence's context stays in the
// record. Lookups go through a hash map.
#pragma once

#include <cstddef>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace radical::managed {

struct ExceptionRecord {
    std::string text;         // il2cpp_format_exception: type and message
    std::string trace;        // the managed stack, empty when the backend records none
    std::string method;       // the managed method it left ("Class.Method"), empty when unknown
    std::string first_where;  // the first occurrence's context (entry point, asset)
    std::string first_phase;
    int count = 0;
};

class ExceptionTable {
public:
    // Counts an exception that left `method` (any stable identity; null when unknown). Returns the record and
    // whether it's new. Without a method, the context `where` stands in for it.
    ExceptionRecord& add(const void* method, const std::string& method_name, const std::string& text,
                         const std::string& trace, const std::string& where, const std::string& phase, bool* is_new) {
        build_key(method, where, text, trace);
        auto it = index_.find(key_buf_);
        if (it != index_.end()) {
            ExceptionRecord& r = records_[it->second];
            r.count++;
            if (is_new) *is_new = false;
            return r;
        }
        const size_t idx = records_.size();
        index_.emplace(key_buf_, idx);
        ExceptionRecord rec;
        rec.text = text;
        rec.trace = trace;
        rec.method = method_name;
        rec.first_where = where;
        rec.first_phase = phase;
        rec.count = 1;
        records_.push_back(std::move(rec));
        if (is_new) *is_new = true;
        return records_.back();
    }

    // Fast path for repeated exceptions: increments the existing record's count with zero heap allocations
    // and returns true if (method/where, text, trace) is already recorded; returns false if new.
    bool increment_if_present(const void* method, const char* where, const char* text, const std::string& trace) {
        build_key(method, where ? where : "", text ? text : "", trace);
        auto it = index_.find(key_buf_);
        const bool hit = (it != index_.end());
        if (hit) records_[it->second].count++;
        if (key_buf_.capacity() > 16384) {
            std::string().swap(key_buf_);
        }
        return hit;
    }

    const std::vector<ExceptionRecord>& records() const { return records_; }

    void clear() {
        records_.clear();
        index_.clear();
        key_buf_.clear();
    }

private:
    void build_key(const void* method, const std::string& where, const std::string& text, const std::string& trace) {
        key_buf_.clear();
        key_buf_.reserve(32 + text.size() + trace.size());
        if (method) {
            char id[32];
            std::snprintf(id, sizeof id, "m%p", method);
            key_buf_ += id;
        } else {
            key_buf_ += 'w';
            key_buf_ += where;
        }
        key_buf_ += '\x1f';
        key_buf_ += text;
        key_buf_ += '\x1f';
        key_buf_ += trace;
    }

    void build_key(const void* method, const char* where, const char* text, const std::string& trace) {
        key_buf_.clear();
        if (method) {
            char id[32];
            std::snprintf(id, sizeof id, "m%p", method);
            key_buf_ += id;
        } else {
            key_buf_ += 'w';
            key_buf_ += where;
        }
        key_buf_ += '\x1f';
        key_buf_ += text;
        key_buf_ += '\x1f';
        key_buf_ += trace;
    }

    std::vector<ExceptionRecord> records_;
    std::unordered_map<std::string, size_t> index_;
    std::string key_buf_;
};

}  // namespace radical::managed
