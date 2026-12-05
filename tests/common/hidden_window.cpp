// Linked into every PC executable except the engine itself (CMakeLists.txt): a test or helper never shows a window on
// the machine it runs on. Any device it makes (directly or through an engine query) is created hidden, whatever the
// caller's environment says: a shell set up for playing (RADICAL_WINDOW=normal) must not leak into a test.
#include <cstdlib>

namespace {

const bool g_hidden = [] {
#ifdef _WIN32
    _putenv_s("RADICAL_WINDOW", "hidden");
#else
    setenv("RADICAL_WINDOW", "hidden", 1);
#endif
    return true;
}();

}  // namespace
