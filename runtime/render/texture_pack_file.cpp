// Texture pack files (texture_pack_file.h).
#include "render/texture_pack_file.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <new>

#ifdef _WIN32
#include <windows.h>
#elif defined(__vita__)
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace radical::render::texture_pack {

namespace {

// Atomic: the preloader's worker reads pages too (texture_pack_preload.h).
std::atomic<int> g_injected_alloc_failures{0};

bool take_injected_alloc_failure() {
    int n = g_injected_alloc_failures.load();
    while (n > 0)
        if (g_injected_alloc_failures.compare_exchange_weak(n, n - 1)) return true;
    return false;
}

bool plain_name(const std::string& n) {
    if (n.empty() || n == "." || n == "..") return false;
    for (char c : n)
        if (c == '/' || c == '\\' || c == ':' || c == '\0') return false;
    return true;
}

bool size_ok(uint64_t size, bool exact, uint64_t bytes, std::string& why) {
    if (exact ? size == bytes : size <= bytes) return true;
    why = std::to_string((unsigned long long)size) + " bytes";
    return false;
}

// The buffer for `size` bytes; false if it can't be allocated.
bool make_room(std::vector<uint8_t>& out, uint64_t size, std::string& why) {
    if (take_injected_alloc_failure() || size > uint64_t(SIZE_MAX)) {
        why = "no memory for its " + std::to_string((unsigned long long)size) + " bytes";
        return false;
    }
    try {
        out.resize(size_t(size));
    } catch (const std::bad_alloc&) {
        out.clear();
        why = "no memory for its " + std::to_string((unsigned long long)size) + " bytes";
        return false;
    }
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

// The handle's own type, attributes and size are checked, then its bytes read. Closes `h`.
ReadResult read_handle(HANDLE h, bool exact, uint64_t bytes, std::vector<uint8_t>& out, std::string& why) {
    ReadResult r = ReadResult::Invalid;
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
    } else if (size_ok(uint64_t(size.QuadPart), exact, bytes, why)) {
        if (!make_room(out, uint64_t(size.QuadPart), why)) {
            r = ReadResult::NoMemory;
        } else {
            size_t got = 0;
            r = ReadResult::Ok;
            while (got < out.size()) {
                DWORD n = 0;
                const DWORD want = DWORD(std::min<size_t>(out.size() - got, size_t(1) << 30));
                if (!ReadFile(h, out.data() + got, want, &n, nullptr) || n == 0) {
                    why = "a read failed";
                    r = ReadResult::Invalid;
                    break;
                }
                got += n;
            }
        }
    }
    CloseHandle(h);
    if (r != ReadResult::Ok) out.clear();
    return r;
}

// NtCreateFile, for opening a file relative to a folder's handle (no path lookup of the folder).
struct NtUnicodeString {
    USHORT Length, MaximumLength;
    PWSTR Buffer;
};
struct NtObjectAttributes {
    ULONG Length;
    HANDLE RootDirectory;
    NtUnicodeString* ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor, SecurityQualityOfService;
};
struct NtIoStatusBlock {
    union {
        LONG Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
};
using NtCreateFileFn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, NtObjectAttributes*, NtIoStatusBlock*, PLARGE_INTEGER, ULONG, ULONG, ULONG,
                                    ULONG, PVOID, ULONG);

NtCreateFileFn nt_create_file() {
    static NtCreateFileFn f = [] {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        return nt ? reinterpret_cast<NtCreateFileFn>(reinterpret_cast<void*>(GetProcAddress(nt, "NtCreateFile"))) : nullptr;
    }();
    return f;
}
#elif defined(__vita__)
ReadResult read_fd(SceUID fd, bool exact, uint64_t bytes, std::vector<uint8_t>& out, std::string& why) {
    ReadResult r = ReadResult::Invalid;
    SceIoStat st;
    if (sceIoGetstatByFd(fd, &st) < 0) {
        why = "no status";
    } else if (!SCE_S_ISREG(st.st_mode)) {
        why = "not a regular file";
    } else if (st.st_size < 0) {
        why = "no size";
    } else if (size_ok(uint64_t(st.st_size), exact, bytes, why)) {
        if (!make_room(out, uint64_t(st.st_size), why)) {
            r = ReadResult::NoMemory;
        } else {
            size_t got = 0;
            r = ReadResult::Ok;
            while (got < out.size()) {
                const int n = sceIoPread(fd, out.data() + got, SceSize(std::min<size_t>(out.size() - got, size_t(1) << 24)),
                                         SceOff(got));
                if (n <= 0) {
                    why = "a read failed";
                    r = ReadResult::Invalid;
                    break;
                }
                got += size_t(n);
            }
        }
    }
    sceIoClose(fd);
    if (r != ReadResult::Ok) out.clear();
    return r;
}
#else
ReadResult read_fd(int fd, bool exact, uint64_t bytes, std::vector<uint8_t>& out, std::string& why) {
    ReadResult r = ReadResult::Invalid;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        why = "not a regular file";
    } else if (size_ok(uint64_t(st.st_size), exact, bytes, why)) {
        if (!make_room(out, uint64_t(st.st_size), why)) {
            r = ReadResult::NoMemory;
        } else {
            size_t got = 0;
            r = ReadResult::Ok;
            while (got < out.size()) {
                const ssize_t n = ::read(fd, out.data() + got, out.size() - got);
                if (n <= 0) {
                    why = "a read failed";
                    r = ReadResult::Invalid;
                    break;
                }
                got += size_t(n);
            }
        }
    }
    ::close(fd);
    if (r != ReadResult::Ok) out.clear();
    return r;
}
#endif

}  // namespace

PackFolder::~PackFolder() { close(); }

bool PackFolder::is_open() const {
#ifdef _WIN32
    return handle_ != nullptr;
#elif !defined(__vita__)
    return fd_ >= 0;
#else
    return open_;
#endif
}

void PackFolder::close() {
#ifdef _WIN32
    if (handle_) CloseHandle(HANDLE(handle_));
    handle_ = nullptr;
#elif !defined(__vita__)
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
#else
    open_ = false;
#endif
    path_.clear();
}

bool PackFolder::open(const std::string& dir, std::string& why) {
    close();
#ifdef _WIN32
    const std::wstring w = wide(dir);
    if (w.empty()) {
        why = "not a UTF-8 path";
        return false;
    }
    // No FILE_SHARE_DELETE: while this handle is open the folder can't be renamed or removed.
    HANDLE h = CreateFileW(w.c_str(), FILE_LIST_DIRECTORY | FILE_TRAVERSE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        why = "the folder can't be opened";
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(h);
        why = "not a folder";
        return false;
    }
    if (!nt_create_file()) {
        CloseHandle(h);
        why = "no NtCreateFile";
        return false;
    }
    handle_ = h;
#elif defined(__vita__)
    const SceUID d = sceIoDopen(dir.c_str());
    if (d < 0) {
        why = "the folder can't be opened";
        return false;
    }
    sceIoDclose(d);
    open_ = true;
#else
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        why = "the folder can't be opened";
        return false;
    }
    fd_ = fd;
#endif
    path_ = dir;
    return true;
}

ReadResult PackFolder::read(const std::string& name, uint64_t bytes, bool exact, std::vector<uint8_t>& out, std::string& why) const {
    out.clear();
    if (!is_open()) {
        why = "the pack's folder isn't open";
        return ReadResult::Invalid;
    }
    if (!plain_name(name)) {
        why = "not a plain file name";
        return ReadResult::Invalid;
    }
#ifdef _WIN32
    std::wstring w = wide(name);
    if (w.empty() || w.size() > 32767) {
        why = "not a UTF-8 name";
        return ReadResult::Invalid;
    }
    NtUnicodeString us{USHORT(w.size() * 2), USHORT(w.size() * 2), &w[0]};
    NtObjectAttributes oa{sizeof(NtObjectAttributes), HANDLE(handle_), &us, 0x40 /* OBJ_CASE_INSENSITIVE */, nullptr, nullptr};
    NtIoStatusBlock io{};
    HANDLE h = nullptr;
    // FILE_OPEN; FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_SEQUENTIAL_ONLY |
    // FILE_OPEN_REPARSE_POINT: an existing file only, never a folder, never through a reparse point.
    const LONG st = nt_create_file()(&h, FILE_GENERIC_READ, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, 1,
                                     0x40 | 0x20 | 0x4 | 0x00200000, nullptr, 0);
    if (st < 0 || !h) {
        char code[16];
        std::snprintf(code, sizeof code, "0x%08lx", (unsigned long)st);
        why = std::string("can't be opened (") + code + ")";
        return ReadResult::Invalid;
    }
    return read_handle(h, exact, bytes, out, why);
#elif defined(__vita__)
    const SceUID fd = sceIoOpen((path_ + "/" + name).c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) {
        why = "can't be opened";
        return ReadResult::Invalid;
    }
    return read_fd(fd, exact, bytes, out, why);
#else
    const int fd = ::openat(fd_, name.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        why = "can't be opened (or a symbolic link)";
        return ReadResult::Invalid;
    }
    return read_fd(fd, exact, bytes, out, why);
#endif
}

bool read_whole_file(const std::string& path, size_t limit, std::vector<uint8_t>& out, std::string& why) {
    out.clear();
#ifdef _WIN32
    const std::wstring w = wide(path);
    if (w.empty()) {
        why = "not a UTF-8 path";
        return false;
    }
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        why = "can't be opened";
        return false;
    }
    return read_handle(h, false, limit, out, why) == ReadResult::Ok;
#elif defined(__vita__)
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) {
        why = "can't be opened";
        return false;
    }
    return read_fd(fd, false, limit, out, why) == ReadResult::Ok;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        why = "can't be opened (or a symbolic link)";
        return false;
    }
    return read_fd(fd, false, limit, out, why) == ReadResult::Ok;
#endif
}

bool read_contained_file(const std::string& dir, const std::string& name, uint64_t bytes, std::vector<uint8_t>& out,
                         std::string& why) {
    PackFolder f;
    if (!f.open(dir, why)) return false;
    return f.read(name, bytes, true, out, why) == ReadResult::Ok;
}

void inject_read_alloc_failures(int n) { g_injected_alloc_failures = n > 0 ? n : 0; }

}  // namespace radical::render::texture_pack
