// Entry-point registration for consolidated native test runner executables (CMakeLists.txt).
// Each consolidated test defines its entry point with RADICAL_TEST_MAIN() or
// RADICAL_TEST_MAIN(int argc, char** argv). When RADICAL_TEST_RUNNER_NAME is defined on the
// translation unit, the entry point registers with the shared runner; otherwise it compiles as
// a normal standalone main().
#pragma once

namespace radical::test_runner {

using EntryFn = int (*)(int argc, char** argv);

void register_test(const char* name, EntryFn fn);

template <class R>
inline int invoke(R (*fn)(), int, char**) {
    return fn();
}

template <class R>
inline int invoke(R (*fn)(int, char**), int argc, char** argv) {
    return fn(argc, argv);
}

struct AutoRegister {
    AutoRegister(const char* name, EntryFn fn) { register_test(name, fn); }
};

}  // namespace radical::test_runner

#ifdef RADICAL_TEST_RUNNER_NAME
#define RADICAL_TEST_MAIN(...)                                                                           \
    static int radical_test_body(__VA_ARGS__);                                                           \
    namespace {                                                                                          \
    int radical_test_dispatch(int argc, char** argv) {                                                   \
        return ::radical::test_runner::invoke(&radical_test_body, argc, argv);                           \
    }                                                                                                    \
    const ::radical::test_runner::AutoRegister radical_test_reg(RADICAL_TEST_RUNNER_NAME,                \
                                                                &radical_test_dispatch);                 \
    }                                                                                                    \
    static int radical_test_body(__VA_ARGS__)
#else
#define RADICAL_TEST_MAIN(...) int main(__VA_ARGS__)
#endif
