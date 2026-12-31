// Unit tests for player/test_calls path canonicalization and sandbox boundary checks.
#include <cstdio>

#include "core/platform.h"
#include "player/test_calls.h"
#include "test_runner.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

}  // namespace

RADICAL_TEST_MAIN() {
    using namespace radical::player::test_calls;

#ifdef _WIN32
    expect(path_inside("C:\\w\\sandbox\\a", "C:\\w\\sandbox"), "win32 child inside sandbox");
    expect(path_inside("C:/w/SANDBOX/a/b", "C:\\w\\sandbox"), "win32 case-insensitive and forward slashes");
    expect(!path_inside("C:\\w\\sandbox2\\a", "C:\\w\\sandbox"), "win32 sibling prefix rejected");
    expect(!path_inside("C:\\w\\sandbox\\..\\other", "C:\\w\\sandbox"), "win32 parent escape rejected");
    expect(sandbox_problem("C:\\w", "C:\\w\\sandbox", "C:\\w\\sandbox\\p", "C:\\w\\sandbox\\prefs.txt",
                           "C:\\w\\sandbox\\temp")
               .empty(),
           "win32 valid sandbox");
#else
    expect(path_inside("/w/sandbox", "/w/sandbox"), "posix exact match");
    expect(path_inside("/w/sandbox/a/b", "/w/sandbox"), "posix child inside sandbox");
    expect(path_inside("/w/sandbox/./a/../b", "/w/sandbox"), "posix normalized child inside sandbox");
    expect(path_inside("/a", "/"), "posix child under root");
    expect(!path_inside("/w/sandbox2", "/w/sandbox"), "posix sibling prefix rejected");
    expect(!path_inside("/w/sandbox/../other", "/w/sandbox"), "posix parent escape rejected");
    expect(!path_inside("/w/sandbox\\x", "/w/sandbox"), "posix backslash in component rejected");
    expect(!path_inside("/w/sandbox/a\\b", "/w/sandbox"), "posix backslash in child component rejected");
    expect(!path_inside("/w/sandbox", "/w/sand\\box"), "posix backslash in dir rejected");
    expect(!path_inside("w/sandbox/a", "/w/sandbox"), "posix relative path rejected");
    expect(!path_inside("/w/SANDBOX/a", "/w/sandbox"), "posix case-sensitive mismatch rejected");
    expect(sandbox_problem("/w", "/w/sandbox", "/w/sandbox/p", "/w/sandbox/prefs.txt", "/w/sandbox/temp").empty(),
           "posix valid sandbox");
    expect(!sandbox_problem("/w", "/w/sandbox", "/w/sandbox\\p", "/w/sandbox/prefs.txt", "/w/sandbox/temp").empty(),
           "posix backslash sandbox escape rejected");
#endif

    expect(radical::platform::process_age_ms() >= 0.0, "process_age_ms is non-negative");

    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    return 0;
}
