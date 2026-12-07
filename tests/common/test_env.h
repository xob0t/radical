#pragma once

#include <cstdlib>

namespace radical::test {

// Portable environment variable setter matching _putenv_s semantics (empty value unsets).
inline void set_env(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (!value || !*value) ::unsetenv(name);
    else ::setenv(name, value, 1);
#endif
}

}  // namespace radical::test
