// Windows UTF-8 directory creation helper for platform_win32.cpp.
// Header-only so PC unit tests can exercise the exact CreateDirectoryW / GetFileAttributesW path.
#pragma once

#ifdef _WIN32
#include <windows.h>

#include <string>
#include <vector>

namespace radical::platform::detail {

inline bool make_dir_utf8(const std::string& path) {
    if (path.empty()) return false;
    const int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (n <= 0) return false;
    std::vector<wchar_t> wide(static_cast<size_t>(n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(), n) <= 0) return false;
    if (CreateDirectoryW(wide.data(), nullptr)) return true;
    const DWORD a = GetFileAttributesW(wide.data());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

}  // namespace radical::platform::detail
#endif
