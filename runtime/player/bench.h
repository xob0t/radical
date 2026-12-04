// Generic managed microbenchmark entrypoint hook (RADICAL_BENCH_ENTRY).
// When RADICAL_BENCH_ENTRY=<Namespace.Class::Method> is set, PC and PS Vita hosts
// initialize the managed runtime and icalls, skip scene/asset loading, invoke the
// named static 0-arg method, write the icall report, and exit.
#pragma once

#include <string>

namespace radical::player {

// Non-null when RADICAL_BENCH_ENTRY is set to a non-empty string.
const char* bench_entry();

// Parses "Namespace.Class::Method" (or "Class::Method") into namespace, type, and method names.
inline bool parse_bench_entry(const char* entry, std::string& ns, std::string& type_name, std::string& method_name) {
    ns.clear();
    type_name.clear();
    method_name.clear();
    if (!entry || !*entry) return false;
    std::string s(entry);
    size_t colons = s.find("::");
    if (colons == std::string::npos || colons == 0 || colons + 2 >= s.size()) return false;
    if (s.find("::", colons + 2) != std::string::npos) return false;
    std::string full_type = s.substr(0, colons);
    method_name = s.substr(colons + 2);
    if (method_name.find('.') != std::string::npos || method_name.find('/') != std::string::npos) return false;
    size_t slash = full_type.find('/');
    size_t search_end = (slash == std::string::npos) ? full_type.size() : slash;
    size_t dot = full_type.rfind('.', search_end == 0 ? 0 : search_end - 1);
    if (dot != std::string::npos && dot < search_end) {
        ns = full_type.substr(0, dot);
        type_name = full_type.substr(dot + 1);
    } else {
        type_name = full_type;
    }
    return !type_name.empty() && !method_name.empty();
}

// Invokes the named static 0-arg managed method and writes report_path (if non-empty).
// Returns 0 on success, 1 on lookup/parse failure or uncaught managed exception.
int run_bench(const char* entry, const std::string& report_path);

}  // namespace radical::player
