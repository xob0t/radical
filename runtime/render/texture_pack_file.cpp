// Texture pack files (texture_pack_file.h).
#include "render/texture_pack_file.h"

#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#elif defined(__vita__)
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace radical::render::texture_pack {

namespace {

bool plain_name(const std::string& n) {
    if (n.empty() || n == "." || n == "..") return false;
    for (char c : n)
        if (c == '/' || c == '\\' || c == ':' || c == '\0') return false;
    return true;
}

#ifdef _WIN32
std::wstring wide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), &w[0], n);
    return w;
}

// Opens without following a reparse point; the handle's own type, attributes and size are checked.
bool read_handle(const std::wstring& path, bool exact, uint64_t bytes, std::vector<uint8_t>& out, std::string& why) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        why = "can't be opened";
        return false;
    }
    bool ok = false;
    BY_HANDLE_FILE_INFORMATION info;
    LARGE_INTEGER size;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info)) {
        why = "not a file";
    } else if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        why = "a symbolic link or other reparse point";
    } else if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        why = "a folder";
    } else if (!GetFileSizeEx(h, &size) || size.QuadPart < 0) {
        why = "no size";
    } else if (exact ? uint64_t(size.QuadPart) != bytes : uint64_t(size.QuadPart) > bytes) {
        why = std::to_string(size.QuadPart) + " bytes";
    } else {
        out.resize(size_t(size.QuadPart));
        size_t got = 0;
        ok = true;
        while (got < out.size()) {
            DWORD n = 0;
            const DWORD want = DWORD(std::min<size_t>(out.size() - got, size_t(1) << 30));
            if (!ReadFile(h, out.data() + got, want, &n, nullptr) || n == 0) {
                why = "a read failed";
                ok = false;
                break;
            }
            got += n;
        }
    }
    CloseHandle(h);
    if (!ok) out.clear();
    return ok;
}
#elif defined(__vita__)
// The Vita's file systems have no links: a regular file by sceIoGetstat, then read whole.
bool read_path(const std::string& path, bool exact, uint64_t bytes, std::vector<uint8_t>& out, std::string& why) {
    SceIoStat st;
    if (sceIoGetstat(path.c_str(), &st) < 0) {
        why = "can't be opened";
        return false;
    }
    if (!SCE_S_ISREG(st.st_mode)) {
        why = "not a regular file";
        return false;
    }
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) {
        why = "can't be opened";
        return false;
    }
    const SceOff size = sceIoLseek(fd, 0, SCE_SEEK_END);
    bool ok = false;
    if (size < 0 || (exact ? uint64_t(size) != bytes : uint64_t(size) > bytes)) {
        why = std::to_string((long long)size) + " bytes";
    } else {
        sceIoLseek(fd, 0, SCE_SEEK_SET);
        out.resize(size_t(size));
        size_t got = 0;
        ok = true;
        while (got < out.size()) {
            const int n = sceIoRead(fd, out.data() + got, SceSize(std::min<size_t>(out.size() - got, size_t(1) << 24)));
            if (n <= 0) {
                why = "a read failed";
                ok = false;
                break;
            }
            got += size_t(n);
        }
    }
    sceIoClose(fd);
    if (!ok) out.clear();
    return ok;
}
#else
bool read_path(const std::string& path, bool exact, uint64_t bytes, std::vector<uint8_t>& out, std::string& why) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        why = "can't be opened (or a symbolic link)";
        return false;
    }
    struct stat st;
    bool ok = false;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        why = "not a regular file";
    } else if (exact ? uint64_t(st.st_size) != bytes : uint64_t(st.st_size) > bytes) {
        why = std::to_string((long long)st.st_size) + " bytes";
    } else {
        out.resize(size_t(st.st_size));
        size_t got = 0;
        ok = true;
        while (got < out.size()) {
            const ssize_t n = ::read(fd, out.data() + got, out.size() - got);
            if (n <= 0) {
                why = "a read failed";
                ok = false;
                break;
            }
            got += size_t(n);
        }
    }
    ::close(fd);
    if (!ok) out.clear();
    return ok;
}
#endif

}  // namespace

bool read_whole_file(const std::string& path, size_t limit, std::vector<uint8_t>& out, std::string& why) {
#ifdef _WIN32
    const std::wstring w = wide(path);
    if (w.empty()) {
        why = "not a UTF-8 path";
        return false;
    }
    return read_handle(w, false, limit, out, why);
#else
    return read_path(path, false, limit, out, why);
#endif
}

bool read_contained_file(const std::string& dir, const std::string& name, uint64_t bytes, std::vector<uint8_t>& out,
                         std::string& why) {
    if (!plain_name(name)) {
        why = "not a plain file name";
        return false;
    }
#ifdef _WIN32
    const std::wstring w = wide(dir + "\\" + name);
    if (w.empty()) {
        why = "not a UTF-8 path";
        return false;
    }
    return read_handle(w, true, bytes, out, why);
#else
    return read_path(dir + "/" + name, true, bytes, out, why);
#endif
}

}  // namespace radical::render::texture_pack
