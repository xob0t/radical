// Texture pack files (texture_pack_file.h).
#include "render/texture_pack_file.h"
#include "core/mutex.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <new>

#ifdef _WIN32
#include <windows.h>
#elif defined(__vita__)
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include "serialize/io.h"
#include "serialize/pooled_fs.h"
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

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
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
using Handle = HANDLE;
#elif defined(__vita__)
using Handle = SceUID;
#else
using Handle = int;
#endif

// One positional read of at most kReadChunk bytes: the bytes read, 0 at the end, < 0 on failure.
long read_piece(Handle h, uint8_t* buf, size_t n, uint64_t offset) {
#ifdef _WIN32
    OVERLAPPED ov{};
    ov.Offset = DWORD(offset);
    ov.OffsetHigh = DWORD(offset >> 32);
    DWORD got = 0;
    if (!ReadFile(h, buf, DWORD(n), &got, &ov)) return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return long(got);
#elif defined(__vita__)
    return long(sceIoPread(h, buf, SceSize(n), SceOff(offset)));
#elif defined(__SWITCH__)
    // libnx devoptab has no pread. Keep each seek/read pair atomic against preload reads.
    static platform::Mutex mutex;
    std::lock_guard<platform::Mutex> lock(mutex);
    if (::lseek(h, off_t(offset), SEEK_SET) < 0) return -1;
    return long(::read(h, buf, n));
#else
    const ssize_t got = ::pread(h, buf, n, off_t(offset));
    return long(got);
#endif
}

// One call to the device, between the gate's enter() and leave(): the time enter() held it back is
// counted, and leave() always follows.
class GateCall {
public:
    GateCall(const ReadGate* gate, ReadTimes* times) : gate_(gate) {
        if (!gate_) return;
        if (!times) {
            gate_->enter();
            return;
        }
        const double t0 = now_seconds();
        gate_->enter();
        times->gated += now_seconds() - t0;
    }
    ~GateCall() {
        if (gate_) gate_->leave();
    }
    GateCall(const GateCall&) = delete;
    GateCall& operator=(const GateCall&) = delete;

private:
    const ReadGate* gate_;
};

// `dst[0..bytes)` filled from `offset` on, in pieces of kReadChunk, each one call through the
// gate. times->read gets the pieces' time, and only theirs. `io_mu`, if given, serialises
// concurrent positional reads on one handle (used on the Vita, where SceIofilemgr's reentrancy
// for concurrent sceIoPread on one SceUID isn't documented; with yielding on it is uncontended).
bool read_range(Handle h, uint64_t offset, uint8_t* dst, size_t bytes, const ReadGate* gate, ReadTimes* times,
                std::string& why, platform::Mutex* io_mu = nullptr) {
    size_t got = 0;
    while (got < bytes) {
        long n;
        {
            GateCall call(gate, times);
            const double t0 = now_seconds();
            if (io_mu) {
                std::lock_guard<platform::Mutex> lk(*io_mu);
                n = read_piece(h, dst + got, std::min(bytes - got, kReadChunk), offset + got);
            } else {
                n = read_piece(h, dst + got, std::min(bytes - got, kReadChunk), offset + got);
            }
            if (times) times->read += now_seconds() - t0;
        }
        if (n <= 0) {
            why = n == 0 ? "the file ends early" : "a read failed";
            return false;
        }
        got += size_t(n);
    }
    return true;
}

void close_handle(Handle h) {
#ifdef _WIN32
    CloseHandle(h);
#elif defined(__vita__)
    sceIoClose(h);
#else
    ::close(h);
#endif
}

// The handle's own type and size: a regular file (not a reparse point, folder or device). Its size,
// or false with the reason.
bool regular_size(Handle h, uint64_t& size, std::string& why) {
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION info;
    LARGE_INTEGER sz;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info)) {
        why = "not a file";
        return false;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        why = "a symbolic link or other reparse point";
        return false;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        why = "a folder";
        return false;
    }
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        why = "no size";
        return false;
    }
    size = uint64_t(sz.QuadPart);
#elif defined(__vita__)
    SceIoStat st;
    if (sceIoGetstatByFd(h, &st) < 0) {
        why = "no status";
        return false;
    }
    if (!SCE_S_ISREG(st.st_mode)) {
        why = "not a regular file";
        return false;
    }
    if (st.st_size < 0) {
        why = "no size";
        return false;
    }
    size = uint64_t(st.st_size);
#else
    struct stat st;
    if (fstat(h, &st) != 0 || !S_ISREG(st.st_mode)) {
        why = "not a regular file";
        return false;
    }
    size = uint64_t(st.st_size);
#endif
    return true;
}

// The handle's type and size are checked, then its bytes read. Closes `h`. No gate.
ReadResult read_handle(Handle h, uint64_t limit, std::vector<uint8_t>& out, std::string& why) {
    ReadResult r = ReadResult::Invalid;
    uint64_t size = 0;
    if (regular_size(h, size, why) && size_ok(size, false, limit, why)) {
        if (!make_room(out, size, why)) r = ReadResult::NoMemory;
        else if (read_range(h, 0, out.data(), out.size(), nullptr, nullptr, why)) r = ReadResult::Ok;
    }
    close_handle(h);
    if (r != ReadResult::Ok) out.clear();
    return r;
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
#endif

}  // namespace

struct PackFolder::Container {
    std::string name;
    uint64_t size = 0;
    Handle h{};
#ifdef __vita__
    // Serialises concurrent sceIoPread calls on this SceUID (e.g. RADICAL_TEXTURE_PACK_YIELD=0).
    mutable platform::Mutex io_mu;
#endif
};

PackFolder::PackFolder() = default;
PackFolder::~PackFolder() { close(); }

bool PackFolder::is_open() const {
#ifdef _WIN32
    return handle_ != nullptr;
#elif !defined(__vita__) && !defined(__SWITCH__)
    return fd_ >= 0;
#else
    return open_;
#endif
}

void PackFolder::close() {
    for (auto& c : containers_) {
        close_handle(c->h);
#ifdef __vita__
        serialize::external_descriptor_closed();  // a container's descriptor is out of the loader's budget
#endif
    }
    containers_.clear();
#ifdef _WIN32
    if (handle_) CloseHandle(HANDLE(handle_));
    handle_ = nullptr;
#elif !defined(__vita__) && !defined(__SWITCH__)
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
#elif defined(__SWITCH__)
    struct stat st {};
    if (::stat(dir.c_str(), &st) || !S_ISDIR(st.st_mode)) {
        why = "not a folder";
        return false;
    }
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

namespace {

// Opens a plain file name in the folder without following a link: the handle, or false with why.
#ifdef _WIN32
bool open_in(void* folder, const std::string& name, bool sequential, Handle& out, std::string& why) {
    std::wstring w = wide(name);
    if (w.empty() || w.size() > 32767) {
        why = "not a UTF-8 name";
        return false;
    }
    NtUnicodeString us{USHORT(w.size() * 2), USHORT(w.size() * 2), &w[0]};
    NtObjectAttributes oa{sizeof(NtObjectAttributes), HANDLE(folder), &us, 0x40 /* OBJ_CASE_INSENSITIVE */, nullptr, nullptr};
    NtIoStatusBlock io{};
    HANDLE h = nullptr;
    // FILE_OPEN; FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT (and
    // FILE_SEQUENTIAL_ONLY for a file read once, whole): an existing file only, never a folder, never
    // through a reparse point. Shared for reading only: no one may write, rename or delete it while
    // it is open.
    const ULONG options = 0x40 | 0x20 | 0x00200000 | (sequential ? 0x4 : 0);
    const LONG st = nt_create_file()(&h, FILE_GENERIC_READ, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, 1, options,
                                     nullptr, 0);
    if (st < 0 || !h) {
        char code[16];
        std::snprintf(code, sizeof code, "0x%08lx", (unsigned long)st);
        why = std::string("can't be opened (") + code + ")";
        return false;
    }
    out = h;
    return true;
}
#elif defined(__vita__) || defined(__SWITCH__)
bool open_in(const std::string& dir, const std::string& name, Handle& out, std::string& why) {
#ifdef __SWITCH__
    // Both sdmc and romfs have no symbolic links. The caller checked plain_name.
    const int fd = ::open((dir + "/" + name).c_str(), O_RDONLY);
#else
    const SceUID fd = serialize::vita_open((dir + "/" + name).c_str(), SCE_O_RDONLY, 0, false);
#endif
    if (fd < 0) {
        why = "can't be opened";
        return false;
    }
    out = fd;
    return true;
}
#else
bool open_in(int folder, const std::string& name, Handle& out, std::string& why) {
    const int fd = ::openat(folder, name.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        why = "can't be opened (or a symbolic link)";
        return false;
    }
    out = fd;
    return true;
}
#endif

}  // namespace

ReadResult PackFolder::read_manifest(const std::string& name, size_t limit, std::vector<uint8_t>& out, std::string& why) const {
    out.clear();
    if (!is_open()) {
        why = "the pack's folder isn't open";
        return ReadResult::Invalid;
    }
    if (!plain_name(name)) {
        why = "not a plain file name";
        return ReadResult::Invalid;
    }
    Handle h{};
#ifdef _WIN32
    if (!open_in(handle_, name, true, h, why)) return ReadResult::Invalid;
#elif defined(__vita__) || defined(__SWITCH__)
    if (!open_in(path_, name, h, why)) return ReadResult::Invalid;
#else
    if (!open_in(fd_, name, h, why)) return ReadResult::Invalid;
#endif
    return read_handle(h, limit, out, why);
}

int PackFolder::open_container(const std::string& name, uint64_t size, std::string& why) {
    if (!is_open()) {
        why = "the pack's folder isn't open";
        return -1;
    }
    if (!plain_name(name)) {
        why = "not a plain file name";
        return -1;
    }
    auto c = std::make_unique<Container>();
    c->name = name;
#ifdef _WIN32
    if (!open_in(handle_, name, false, c->h, why)) return -1;
#elif defined(__vita__) || defined(__SWITCH__)
    if (!open_in(path_, name, c->h, why)) return -1;
#else
    if (!open_in(fd_, name, c->h, why)) return -1;
#endif
    uint64_t got = 0;
    if (!regular_size(c->h, got, why) || !size_ok(got, true, size, why)) {
        close_handle(c->h);
        return -1;
    }
    c->size = size;
#ifdef __vita__
    serialize::external_descriptor_opened();  // kept open: out of the loader's descriptor budget
#endif
    containers_.push_back(std::move(c));
    return int(containers_.size() - 1);
}

size_t PackFolder::containers() const { return containers_.size(); }

ReadResult PackFolder::read_into(int c, uint64_t offset, uint64_t bytes, uint8_t* dst, std::string& why,
                                 const ReadGate* gate, ReadTimes* times) const {
    if (times) *times = ReadTimes();
    if (c < 0 || size_t(c) >= containers_.size()) {
        why = "no such container";
        return ReadResult::Invalid;
    }
    const Container& k = *containers_[size_t(c)];
    if (offset > k.size || bytes > k.size - offset) {
        why = "bytes " + std::to_string((unsigned long long)offset) + " + " + std::to_string((unsigned long long)bytes) +
              " are past its container " + k.name + "'s " + std::to_string((unsigned long long)k.size);
        return ReadResult::Invalid;
    }
    if (bytes > uint64_t(SIZE_MAX)) {
        why = "bytes " + std::to_string((unsigned long long)bytes) + " exceed addressable range";
        return ReadResult::Invalid;
    }
    if (bytes > 0 && !dst) {
        why = "null destination buffer";
        return ReadResult::Invalid;
    }
#ifdef __vita__
    platform::Mutex* io_mu = &k.io_mu;
#else
    platform::Mutex* io_mu = nullptr;
#endif
    if (!read_range(k.h, offset, dst, size_t(bytes), gate, times, why, io_mu)) {
        why = k.name + ": " + why;
        return ReadResult::Invalid;
    }
    return ReadResult::Ok;
}

ReadResult PackFolder::read_at(int c, uint64_t offset, uint64_t bytes, std::vector<uint8_t>& out, std::string& why,
                               const ReadGate* gate, ReadTimes* times) const {
    out.clear();
    if (times) *times = ReadTimes();
    if (c < 0 || size_t(c) >= containers_.size()) {
        why = "no such container";
        return ReadResult::Invalid;
    }
    const Container& k = *containers_[size_t(c)];
    if (offset > k.size || bytes > k.size - offset) {
        why = "bytes " + std::to_string((unsigned long long)offset) + " + " + std::to_string((unsigned long long)bytes) +
              " are past its container " + k.name + "'s " + std::to_string((unsigned long long)k.size);
        return ReadResult::Invalid;
    }
    if (!make_room(out, bytes, why)) return ReadResult::NoMemory;
    const ReadResult r = read_into(c, offset, bytes, out.data(), why, gate, times);
    if (r != ReadResult::Ok) out.clear();
    return r;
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
    return read_handle(h, limit, out, why) == ReadResult::Ok;
#elif defined(__vita__)
    const SceUID fd = serialize::vita_open(path.c_str(), SCE_O_RDONLY, 0, false);
    if (fd < 0) {
        why = "can't be opened";
        return false;
    }
    return read_handle(fd, limit, out, why) == ReadResult::Ok;
#else
#ifdef __SWITCH__
    const int fd = ::open(path.c_str(), O_RDONLY);
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW);
#endif
    if (fd < 0) {
        why = "can't be opened (or a symbolic link)";
        return false;
    }
    return read_handle(fd, limit, out, why) == ReadResult::Ok;
#endif
}

void inject_read_alloc_failures(int n) { g_injected_alloc_failures = n > 0 ? n : 0; }

}  // namespace radical::render::texture_pack
