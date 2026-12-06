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

// RAII unique temporary directory under the system temp folder, removed on destruction.
class TempDir {
public:
    explicit TempDir(const char* prefix = "radical-test-") {
        static std::atomic<uint64_t> seq{0};
        const auto stamp = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const auto base = std::filesystem::temp_directory_path();
        for (int attempt = 0; attempt < 64; attempt++) {
            const uint64_t id = seq.fetch_add(1, std::memory_order_relaxed);
            auto candidate = base / (std::string(prefix) + std::to_string(stamp) + "-" + std::to_string(id));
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
    std::filesystem::path path_;
};

}  // namespace radical::test

#define TEST_CHECK(cond, ...) ::radical::test::check(static_cast<bool>(cond), __VA_ARGS__)
#define TEST_EQ(got, want, what) ::radical::test::expect_eq((got), (want), (what))
#define TEST_NEAR(got, want, eps, what) ::radical::test::expect_near((got), (want), (eps), (what))
