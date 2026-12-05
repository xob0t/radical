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
        std::string key;
        key.reserve(32 + text.size() + trace.size());
        if (method) {
            char id[32];
            std::snprintf(id, sizeof id, "m%p", method);
            key += id;
        } else {
            key += "w";
            key += where;
        }
        key += '\x1f';
        key += text;
        key += '\x1f';
        key += trace;
        auto [it, inserted] = index_.try_emplace(std::move(key), records_.size());
        if (inserted) {
            ExceptionRecord rec;
            rec.text = text;
            rec.trace = trace;
            rec.method = method_name;
            rec.first_where = where;
            rec.first_phase = phase;
            records_.push_back(std::move(rec));
        }
        ExceptionRecord& r = records_[it->second];
        r.count++;
        if (is_new) *is_new = inserted;
        return r;
    }

    const std::vector<ExceptionRecord>& records() const { return records_; }

private:
    std::vector<ExceptionRecord> records_;
    std::unordered_map<std::string, size_t> index_;
};

}  // namespace radical::managed
