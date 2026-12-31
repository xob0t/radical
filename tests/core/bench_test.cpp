#include <cstdio>
#include <cstdlib>
#include <string>

#include "player/bench.h"
#include "test_runner.h"

namespace {

int failed = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        failed++;
    }
}

void check_ok(const char* input, const char* want_ns, const char* want_type, const char* want_method) {
    std::string ns, ty, meth;
    const bool ok = radical::player::parse_bench_entry(input, ns, ty, meth);
    expect(ok, input);
    expect(ns == want_ns, (std::string("ns for ") + input + " got '" + ns + "'").c_str());
    expect(ty == want_type, (std::string("type for ") + input + " got '" + ty + "'").c_str());
    expect(meth == want_method, (std::string("method for ") + input + " got '" + meth + "'").c_str());
}

void check_bad(const char* input) {
    std::string ns, ty, meth;
    expect(!radical::player::parse_bench_entry(input, ns, ty, meth), input ? input : "(null)");
}

}  // namespace

RADICAL_TEST_MAIN() {
    check_ok("RubCompat.RubBench::Run", "RubCompat", "RubBench", "Run");
    check_ok("A.B.C::DoWork", "A.B", "C", "DoWork");
    check_ok("GlobalClass::Run", "", "GlobalClass", "Run");
    check_ok("Ns.Outer/Inner::Run", "Ns", "Outer/Inner", "Run");
    check_ok("Outer/Inner::Run", "", "Outer/Inner", "Run");

    check_bad(nullptr);
    check_bad("");
    check_bad("NoMethod");
    check_bad("::Run");
    check_bad("RubCompat.RubBench::");
    check_bad("A::B::C");
    check_bad("A.B::Bad.Method");
    check_bad("A.B::Bad/Method");
    check_bad(".::Run");
    check_bad("Ns.::Run");

    if (failed) return 1;
    std::printf("bench_test: all checks passed\n");
    return 0;
}
