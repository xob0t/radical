#include "player/bench.h"

#include <cstdlib>
#include <cstring>
#include <string>

#include "core/log.h"
#include "core/platform.h"
#include "player/report.h"
#include "player/timing.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::player {

const char* bench_entry() {
    const char* e = std::getenv("RADICAL_BENCH_ENTRY");
    return (e && *e) ? e : nullptr;
}

int run_bench(const char* entry, const std::string& report_path) {
    timing::init();
    std::string ns, type_name, method_name;
    if (!parse_bench_entry(entry, ns, type_name, method_name)) {
        RERROR("bench", "RADICAL_BENCH_ENTRY '%s': expected Namespace.Class::Method", entry ? entry : "");
        if (!report_path.empty()) report::write(report_path);
        return 1;
    }
    Il2CppClass* klass = managed::find_class(ns.c_str(), type_name.c_str());
    if (!klass) {
        RERROR("bench", "class %s%s%s not found", ns.c_str(), ns.empty() ? "" : ".", type_name.c_str());
        if (!report_path.empty()) report::write(report_path);
        return 1;
    }
    const MethodInfo* method = nullptr;
    void* iter = nullptr;
    while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(klass, &iter)) {
        if (il2cpp::il2cpp_method_is_instance(m)) continue;
        if (il2cpp::il2cpp_method_get_param_count(m) != 0) continue;
        if (std::strcmp(il2cpp::il2cpp_method_get_name(m), method_name.c_str()) == 0) {
            method = m;
            break;
        }
    }
    if (!method) {
        RERROR("bench", "static 0-arg method %s not found", entry);
        if (!report_path.empty()) report::write(report_path);
        return 1;
    }
    RLOG("bench", "running %s", entry);
    icalls::set_phase(std::string("bench ") + entry);
    il2cpp::il2cpp_runtime_class_init(klass);
    const double t0 = platform::now();
    const bool ok = managed::invoke(method, nullptr, nullptr, entry);
    RLOG("bench", "%s %s in %.1f ms", entry, ok ? "completed" : "threw", (platform::now() - t0) * 1000.0);
    icalls::set_phase("shutdown");
    if (!report_path.empty()) report::write(report_path);
    return ok ? 0 : 1;
}

}  // namespace radical::player
