// Radical: the PS Vita's device paths, for the file calls of libil2cpp's OS layer and class-library PAL (FilePaths.cpp).
// Plain C++ with no Vita headers, so it is also tested on PC (tests/vita-il2cpp/device_path_test.cpp).
//
// A Vita path starts with a device: "ux0:data/x", "app0:/eboot.bin", "savedata0:". The unityaot-linux class libraries
// take only "/..." as rooted, so Path.GetFullPath joins the current directory (app0:) onto a device path and the PAL
// is handed "app0:/ux0:data/x". The path meant is the one from its last device on: a component that starts with a
// device name and a colon starts a new absolute path, as a leading "/" does in POSIX.
#pragma once

#include <cstddef>

namespace radical_vita {

// A device name as the Vita's are: lower-case letters, then digits (ux0, app0, savedata0, ur0, uma0, host0).
inline size_t device_name_length(const char* s) {
    size_t n = 0;
    while (s[n] >= 'a' && s[n] <= 'z') n++;
    if (n == 0) return 0;
    size_t d = n;
    while (s[d] >= '0' && s[d] <= '9') d++;
    return d > n ? d : 0;
}

// Where the path meant starts in `path`: 0 unless a later component starts with a device and a colon, as in
// "app0:/ux0:data/x" (6, "ux0:data/x"). A colon elsewhere ("ux0:data/a:b", "ux0:data/Save:1") is part of a name.
inline size_t device_path_start(const char* path) {
    if (!path) return 0;
    size_t start = 0;
    for (size_t i = 0; path[i];) {
        size_t n = device_name_length(path + i);
        if (i > 0 && n > 0 && path[i + n] == ':') start = i;
        size_t j = i;
        while (path[j] && path[j] != '/') j++;
        while (path[j] == '/') j++;
        i = j;
    }
    return start;
}

inline const char* device_path(const char* path) { return path ? path + device_path_start(path) : path; }

}  // namespace radical_vita
