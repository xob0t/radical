// Linked into every test executable (CMakeLists.txt): a test never shows a window on the machine it runs on. Any
// device a test makes (directly or through an engine query) is created hidden unless RADICAL_WINDOW says otherwise.
#include <cstdlib>

namespace {

const bool g_hidden = [] {
    if (!std::getenv("RADICAL_WINDOW")) {
#ifdef _WIN32
        _putenv_s("RADICAL_WINDOW", "hidden");
#else
        setenv("RADICAL_WINDOW", "hidden", 0);
#endif
    }
    return true;
}();

}  // namespace
