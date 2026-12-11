// Shared assertion and harness helpers for Radical's C++ unit tests.
// Header-only and self-contained: works both in standalone tests and tests linked against radical_runtime.
#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <sstream>
#include <string>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace radical::icalls {
void* registered_for_test(const char* name);
}  // namespace radical::icalls

namespace radical::test {

inline int g_failures = 0;
inline int g_passed = 0;

inline void record(bool ok, const char* what, bool verbose = false) {
    if (ok) {
        g_passed++;
        if (verbose) std::printf("PASS: %s\n", what);
    } else {
        g_failures++;
        std::printf("FAIL: %s\n", what);
    }
}

inline void check(bool ok, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
inline void check(bool ok, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    record(ok, buf);
}

inline void expect(bool ok, const char* what, bool verbose = true) { record(ok, what, verbose); }
inline void expect(bool ok, const std::string& what, bool verbose = false) { record(ok, what.c_str(), verbose); }

template <class A, class B>
inline void expect_eq(const A& got, const B& want, const char* what) {
    if (got == want) {
        g_passed++;
        return;
    }
    g_failures++;
    std::ostringstream oss;
    oss << "FAIL " << what << ": got " << got << ", want " << want;
    std::printf("%s\n", oss.str().c_str());
}

inline void expect_near(double got, double want, double eps, const char* what) {
    if (std::fabs(got - want) <= eps) {
        g_passed++;
        return;
    }
    g_failures++;
    std::printf("FAIL %s: got %.9g, want %.9g (eps %.3g)\n", what, got, want, eps);
}

template <class F>
inline F test_icall(const char* name) {
    void* fn = radical::icalls::registered_for_test(name);
    if (!fn) {
        g_failures++;
        std::printf("FAIL: no icall %s\n", name);
    }
    return reinterpret_cast<F>(fn);
}

inline int summary(const char* suite = nullptr) {
    if (suite) {
        if (g_failures) {
            std::printf("%s: FAILED (%d failure(s), %d passed)\n", suite, g_failures, g_passed);
            return 1;
        }
        std::printf("%s: ok (%d passed)\n", suite, g_passed);
        return 0;
    }
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}

// RAII unique temporary directory under the system temp folder, removed on destruction. Unique per process and per
// instance (pid, clock stamp, sequence number; an existing directory is never reused), so the same test run by two
// ctest invocations at once (worktrees, gate agents) never shares or deletes the other's files. Use it for every
// test's scratch files instead of a fixed name under temp_directory_path() (std::rand() is unseeded: same name).
class TempDir {
public:
    explicit TempDir(const char* prefix = "radical-test-") {
        static std::atomic<uint64_t> seq{0};
        const auto stamp = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
        const long pid = long(_getpid());
#else
        const long pid = long(getpid());
#endif
        std::error_code tec;
        const auto base = std::filesystem::temp_directory_path(tec);
        if (!tec) sweep_stale(base, prefix);
        for (int attempt = 0; attempt < 64 && !tec; attempt++) {
            const uint64_t id = seq.fetch_add(1, std::memory_order_relaxed);
            auto candidate = base / (std::string(prefix) + std::to_string(pid) + "-" + std::to_string(stamp) + "-" +
                                     std::to_string(id));
            std::error_code ec;
            if (std::filesystem::create_directories(candidate, ec) && !ec) {
                path_ = std::move(candidate);
                break;
            }
        }
    }

    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const { return path_; }
    std::string string() const { return path_.string(); }

private:
    // A test that keeps a file open until it exits (the AssetDatabase on Windows) can't remove its folder; remove
    // this prefix's folders left a day ago or more, so unique names don't pile up in the temp folder. A day is far
    // longer than any test, so no running test's folder goes.
    static void sweep_stale(const std::filesystem::path& base, const std::string& prefix) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24);
        for (fs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) continue;
            // Only TempDir's own names: the prefix, then <pid>-<stamp>-<seq>.
            int dashes = 0;
            bool ours = true;
            for (size_t i = prefix.size(); i < name.size() && ours; i++) {
                if (name[i] == '-') ours = ++dashes <= 2 && name[i - 1] != '-' && i != prefix.size();
                else ours = name[i] >= '0' && name[i] <= '9';
            }
            if (!ours || dashes != 2 || name.back() == '-') continue;
            std::error_code wec;
            const auto when = fs::last_write_time(it->path(), wec);
            if (wec || when > cutoff) continue;
            std::error_code rec;
            fs::remove_all(it->path(), rec);
        }
    }

    std::filesystem::path path_;
};

}  // namespace radical::test

#define TEST_CHECK(cond, ...) ::radical::test::check(static_cast<bool>(cond), __VA_ARGS__)
#define TEST_EQ(got, want, what) ::radical::test::expect_eq((got), (want), (what))
#define TEST_NEAR(got, want, eps, what) ::radical::test::expect_near((got), (want), (eps), (what))
