#include "audio/bank_io.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <new>
#include <vector>

#include "audio/fsb5.h"
#include "serialize/io.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif !defined(__vita__) && !defined(__SWITCH__)
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace radical::audio {

namespace {

namespace ser = serialize;

bool fail(std::string* error, const char* what) {
    if (error) *error = what;
    return false;
}

#if !defined(__vita__) && !defined(__SWITCH__)
// Exact case-sensitive containment check on canonicalized paths (preserving NTFS per-directory
// case sensitivity on Windows and literal backslashes in filenames on POSIX).
bool canonical_path_within_dir(const std::string& path, const std::string& dir) {
    if (dir.empty() || path.size() <= dir.size()) return false;
    std::string norm_dir = dir;
    while (norm_dir.size() > 1 && norm_dir.back() == '/') {
        if (norm_dir.size() == 3 && norm_dir[1] == ':') break;  // keep "X:/"
        norm_dir.pop_back();
    }
    if (path.size() <= norm_dir.size()) return false;
    if (path.compare(0, norm_dir.size(), norm_dir) != 0) return false;
    if (norm_dir.back() == '/') return true;
    return path[norm_dir.size()] == '/';
}

#ifdef _WIN32

std::string normalize_slashes(std::string s) {
    for (char& ch : s) {
        if (ch == '\\') ch = '/';
    }
    return s;
}

bool utf8_to_wide(const std::string& s, std::wstring& out) {
    out.clear();
    if (s.empty()) return true;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return false;
    out.resize(size_t(n));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), out.data(), n) == n;
}

bool wide_to_utf8(const std::wstring& w, std::string& out) {
    out.clear();
    if (w.empty()) return true;
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    out.resize(size_t(n));
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), int(w.size()), out.data(), n, nullptr, nullptr) == n;
}

// Resolves the final normalized DOS path of an already-opened Win32 handle.
// Rejects UNC paths (\\?\UNC\...) and returns a forward-slash UTF-8 drive path ("X:/...").
bool final_path_of_handle(HANDLE h, std::string& out_utf8) {
    out_utf8.clear();
    DWORD need = GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (need == 0) return false;
    std::wstring buf(size_t(need), L'\0');
    DWORD got = GetFinalPathNameByHandleW(h, buf.data(), need, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (got == 0 || got >= need) return false;
    buf.resize(size_t(got));

    // Reject UNC targets (\\?\UNC\...) or unexpected non-drive prefixes.
    if (buf.rfind(L"\\\\?\\UNC\\", 0) == 0) return false;
    if (buf.rfind(L"\\\\?\\", 0) == 0) buf.erase(0, 4);
    if (buf.size() < 3 || buf[1] != L':' || (buf[2] != L'\\' && buf[2] != L'/')) return false;

    if (!wide_to_utf8(buf, out_utf8)) return false;
    out_utf8 = normalize_slashes(std::move(out_utf8));
    // Normalize DOS drive letter to uppercase; leave directory and file component casing exact
    // as returned by GetFinalPathNameByHandleW so case-sensitive NTFS directories stay distinct.
    out_utf8[0] = char(std::toupper(static_cast<unsigned char>(out_utf8[0])));
    return true;
}

struct ScopedHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit ScopedHandle(HANDLE handle) : h(handle) {}
    ~ScopedHandle() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    HANDLE get() const { return h; }
    HANDLE release() {
        HANDLE out_h = h;
        h = INVALID_HANDLE_VALUE;
        return out_h;
    }
};

bool canonicalize_win32_dir(const std::string& dir, std::string& out_utf8) {
    out_utf8.clear();
    if (dir.empty()) return false;
    std::wstring wdir;
    if (!utf8_to_wide(dir, wdir)) return false;
    ScopedHandle h(CreateFileW(wdir.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (h.get() == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileInformationByHandle(h.get(), &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
           final_path_of_handle(h.get(), out_utf8);
}

struct WinFileIdentity {
    DWORD volume_serial = 0;
    DWORD index_high = 0;
    DWORD index_low = 0;
    uint64_t size = 0;
};

class Win32HandleFile final : public ser::IFile {
public:
    Win32HandleFile(HANDLE h, uint64_t size) : h_(h), size_(size) {}
    ~Win32HandleFile() override {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    }
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        if (len == 0) return true;
        LARGE_INTEGER pos;
        pos.QuadPart = LONGLONG(offset);
        if (!SetFilePointerEx(h_, pos, nullptr, FILE_BEGIN)) return false;
        auto* out = static_cast<uint8_t*>(dst);
        size_t remaining = len;
        while (remaining > 0) {
            const DWORD chunk = DWORD(std::min<size_t>(remaining, 16u * 1024u * 1024u));
            DWORD got = 0;
            if (!ReadFile(h_, out, chunk, &got, nullptr) || got == 0) return false;
            out += got;
            remaining -= size_t(got);
        }
        return true;
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    uint64_t size_ = 0;
};

bool verify_win32_handle(HANDLE h, const std::string& canon_sa, const std::string& canon_data,
                         const WinFileIdentity* expected_id, WinFileIdentity& actual_id, std::string& final_path,
                         std::string* error) {
    if (GetFileType(h) != FILE_TYPE_DISK) return fail(error, "bank path is not a regular file");
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info)) return fail(error, "cannot query bank file information");
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return fail(error, "bank path must name a file, not a directory");

    actual_id.volume_serial = info.dwVolumeSerialNumber;
    actual_id.index_high = info.nFileIndexHigh;
    actual_id.index_low = info.nFileIndexLow;
    actual_id.size = (uint64_t(info.nFileSizeHigh) << 32) | uint64_t(info.nFileSizeLow);

    if (!final_path_of_handle(h, final_path)) return fail(error, "cannot resolve canonical bank path");
    if (!canonical_path_within_dir(final_path, canon_sa) && !canonical_path_within_dir(final_path, canon_data))
        return fail(error, "bank path resolves outside allowed game data directories");

    if (expected_id) {
        if (actual_id.volume_serial != expected_id->volume_serial || actual_id.index_high != expected_id->index_high ||
            actual_id.index_low != expected_id->index_low || actual_id.size != expected_id->size)
            return fail(error, "bank file identity changed on reopen");
    }
    return true;
}

#else

class PosixFdFile final : public ser::IFile {
public:
    PosixFdFile(int fd, uint64_t size) : fd_(fd), size_(size) {}
    ~PosixFdFile() override {
        if (fd_ >= 0) ::close(fd_);
    }
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        if (len == 0) return true;
        auto* out = static_cast<uint8_t*>(dst);
        size_t done = 0;
        while (done < len) {
            const ssize_t n = ::pread(fd_, out + done, len - done, off_t(offset + done));
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;
            done += size_t(n);
        }
        return true;
    }

private:
    int fd_ = -1;
    uint64_t size_ = 0;
};

bool canonicalize_posix_dir(const std::string& dir, std::string& out) {
    out.clear();
    if (dir.empty()) return false;
    char buf[PATH_MAX];
    if (!::realpath(dir.c_str(), buf)) return false;
    struct stat st {};
    if (::stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    out = buf;
    return true;
}

#endif  // _WIN32
#endif  // desktop filesystems

}  // namespace

bool open_sandboxed_bank(const std::string& raw_path, const std::string& streaming_assets_dir,
                         const std::string& data_dir, SandboxedBankFile& out, std::string* error) {
    out = SandboxedBankFile();
    std::vector<std::string> candidates;
    if (!resolve_bank_path(raw_path, streaming_assets_dir, data_dir, candidates, error)) return false;

#ifdef _WIN32
    std::string canon_sa, canon_data;
    canonicalize_win32_dir(streaming_assets_dir, canon_sa);
    canonicalize_win32_dir(data_dir, canon_data);
    if (canon_sa.empty() && canon_data.empty()) return fail(error, "allowed bank directories do not exist");

    for (const std::string& cand : candidates) {
        std::wstring wcand;
        if (!utf8_to_wide(cand, wcand)) return fail(error, "invalid UTF-8 in bank path");
        ScopedHandle h(CreateFileW(wcand.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (h.get() == INVALID_HANDLE_VALUE) {
            const DWORD gle = GetLastError();
            if (gle == ERROR_FILE_NOT_FOUND || gle == ERROR_PATH_NOT_FOUND) continue;
            return fail(error, "cannot open bank file");
        }
        WinFileIdentity id{};
        std::string final_path;
        std::string verify_err;
        if (!verify_win32_handle(h.get(), canon_sa, canon_data, nullptr, id, final_path, &verify_err)) {
            if (error) *error = verify_err;
            return false;
        }
        std::unique_ptr<ser::IFile> primary(new (std::nothrow) Win32HandleFile(h.get(), id.size));
        if (!primary) return fail(error, "out of memory");
        h.release();
        auto reopen = [final_path, canon_sa, canon_data, id]() -> std::unique_ptr<ser::IFile> {
            std::wstring wpath;
            if (!utf8_to_wide(final_path, wpath)) return nullptr;
            ScopedHandle h2(CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (h2.get() == INVALID_HANDLE_VALUE) return nullptr;
            WinFileIdentity id2{};
            std::string fp2;
            if (!verify_win32_handle(h2.get(), canon_sa, canon_data, &id, id2, fp2, nullptr)) return nullptr;
            std::unique_ptr<ser::IFile> wrapped(new (std::nothrow) Win32HandleFile(h2.get(), id2.size));
            if (wrapped) h2.release();
            return wrapped;
        };
        out.file = std::make_shared<SharedFile>(std::move(primary), std::move(reopen));
        out.canonical_path = final_path;
        out.cache_key = final_path;
        return true;
    }
    return fail(error, "cannot open bank file");

#elif !defined(__vita__) && !defined(__SWITCH__)
    struct ScopedFd {
        int fd = -1;
        explicit ScopedFd(int descriptor) : fd(descriptor) {}
        ~ScopedFd() {
            if (fd >= 0) ::close(fd);
        }
        ScopedFd(const ScopedFd&) = delete;
        ScopedFd& operator=(const ScopedFd&) = delete;
        int get() const { return fd; }
        int release() {
            int out_fd = fd;
            fd = -1;
            return out_fd;
        }
    };

    std::string canon_sa, canon_data;
    canonicalize_posix_dir(streaming_assets_dir, canon_sa);
    canonicalize_posix_dir(data_dir, canon_data);
    if (canon_sa.empty() && canon_data.empty()) return fail(error, "allowed bank directories do not exist");

    for (const std::string& cand : candidates) {
        ScopedFd fd(::open(cand.c_str(), O_RDONLY | O_NONBLOCK));
        if (fd.get() < 0) {
            if (errno == ENOENT || errno == ENOTDIR) continue;
            return fail(error, "cannot open bank file");
        }
        struct stat st {};
        if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) return fail(error, "bank path is not a regular file");
        char resolved[PATH_MAX];
        if (!::realpath(cand.c_str(), resolved)) return fail(error, "cannot resolve canonical bank path");
        struct stat st_real {};
        if (::stat(resolved, &st_real) != 0 || st_real.st_dev != st.st_dev || st_real.st_ino != st.st_ino)
            return fail(error, "bank path changed while opening");
        const std::string final_path(resolved);
        if (!canonical_path_within_dir(final_path, canon_sa) && !canonical_path_within_dir(final_path, canon_data))
            return fail(error, "bank path resolves outside allowed game data directories");
        const dev_t expect_dev = st.st_dev;
        const ino_t expect_ino = st.st_ino;
        const uint64_t expect_size = uint64_t(st.st_size);
        std::unique_ptr<ser::IFile> primary(new (std::nothrow) PosixFdFile(fd.get(), expect_size));
        if (!primary) return fail(error, "out of memory");
        fd.release();
        auto reopen = [final_path, expect_dev, expect_ino, expect_size]() -> std::unique_ptr<ser::IFile> {
            ScopedFd fd2(::open(final_path.c_str(), O_RDONLY | O_NONBLOCK));
            if (fd2.get() < 0) return nullptr;
            struct stat st2 {};
            if (::fstat(fd2.get(), &st2) != 0 || !S_ISREG(st2.st_mode) || st2.st_dev != expect_dev ||
                st2.st_ino != expect_ino || uint64_t(st2.st_size) != expect_size)
                return nullptr;
            std::unique_ptr<ser::IFile> wrapped(new (std::nothrow) PosixFdFile(fd2.get(), expect_size));
            if (wrapped) fd2.release();
            return wrapped;
        };
        out.file = std::make_shared<SharedFile>(std::move(primary), std::move(reopen));
        out.canonical_path = final_path;
        out.cache_key = final_path;
        return true;
    }
    return fail(error, "cannot open bank file");

#else
    // Vita (ux0:/app0:) and Switch (sdmc:/romfs:) have no symlinks or junctions; resolve_bank_path
    // enforces lexical containment and strict StreamingAssets -> data_dir precedence.
    for (const std::string& cand : candidates) {
        std::unique_ptr<ser::IFile> f = ser::default_file_system().open(cand);
        if (!f) continue;
        const uint64_t expect_size = f->size();
        auto reopen = [cand, expect_size]() -> std::unique_ptr<ser::IFile> {
            std::unique_ptr<ser::IFile> f2 = ser::default_file_system().open(cand);
            if (!f2 || f2->size() != expect_size) return nullptr;
            return f2;
        };
        out.file = std::make_shared<SharedFile>(std::move(f), std::move(reopen));
        out.canonical_path = cand;
        out.cache_key = cand;
        return true;
    }
    return fail(error, "cannot open bank file");
#endif
}

}  // namespace radical::audio
