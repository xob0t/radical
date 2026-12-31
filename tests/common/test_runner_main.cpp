// Shared main() dispatcher for consolidated native C++ test runners (radical_runtime_tests,
// radical_core_tests). Each test still runs in its own OS process via CTest:
//   <runner> --run <name> [args...]
//   <runner> --list
#include "test_runner.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace radical::test_runner {
namespace {

struct Entry {
    std::string name;
    EntryFn fn;
};

std::vector<Entry>& registry() {
    static std::vector<Entry> entries;
    return entries;
}

void print_usage(const char* argv0) {
    std::fprintf(stderr, "Usage:\n  %s --list\n  %s --run <test_name> [args...]\n", argv0, argv0);
}

}  // namespace

void register_test(const char* name, EntryFn fn) {
    if (!name || !*name || !fn) {
        std::fprintf(stderr, "Invalid test registration in runner (empty name or null entry)\n");
        std::fflush(stderr);
        std::abort();
    }
    auto& entries = registry();
    for (const auto& e : entries) {
        if (e.name == name) {
            std::fprintf(stderr, "Duplicate test registered in runner: %s\n", name);
            std::fflush(stderr);
            std::abort();
        }
    }
    entries.push_back(Entry{name, fn});
}

}  // namespace radical::test_runner

int main(int argc, char** argv) {
    using namespace radical::test_runner;
    auto& entries = registry();
    const char* argv0 = (argc > 0 && argv && argv[0]) ? argv[0] : "radical_tests";

    if (argc >= 2 && argv[1] && (std::strcmp(argv[1], "--help") == 0 || std::strcmp(argv[1], "-h") == 0)) {
        print_usage(argv0);
        return 0;
    }

    if (argc == 2 && argv[1] && std::strcmp(argv[1], "--list") == 0) {
        std::vector<const char*> names;
        names.reserve(entries.size());
        for (const auto& e : entries) names.push_back(e.name.c_str());
        std::sort(names.begin(), names.end(), [](const char* a, const char* b) { return std::strcmp(a, b) < 0; });
        for (const char* name : names) std::printf("%s\n", name);
        return 0;
    }

    if (argc >= 3 && argv[1] && argv[2] && std::strcmp(argv[1], "--run") == 0) {
        const char* target = argv[2];
        for (const auto& e : entries) {
            if (e.name == target) {
                std::vector<char*> sub_argv;
                sub_argv.reserve(static_cast<size_t>(argc - 1));
                sub_argv.push_back(argv[0]);
                for (int i = 3; i < argc; ++i) sub_argv.push_back(argv[i]);
                sub_argv.push_back(nullptr);
                return e.fn(static_cast<int>(sub_argv.size() - 1), sub_argv.data());
            }
        }
        std::fprintf(stderr, "Unknown test: %s (use --list to see %zu registered tests)\n", target, entries.size());
        return 2;
    }

    print_usage(argv0);
    return 2;
}
