// Platform-independent pieces of the PS Vita Win32/NT shim (dn2cpp_win32_vita_shim.cpp):
// error mapping, wildcard matching, FILETIME conversion, FILE_FULL_DIR_INFORMATION packing,
// and the MoveFileEx / ReplaceFile sequences over an abstract filesystem. Header-only so
// tests/core/win32_shim_logic_test.cpp runs them on the PC host against a fake filesystem.
// MIT License.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace radical::win32shim {

// Win32 error codes (winerror.h).
constexpr uint32_t kErrSuccess = 0;
constexpr uint32_t kErrInvalidFunction = 1;
constexpr uint32_t kErrFileNotFound = 2;
constexpr uint32_t kErrPathNotFound = 3;
constexpr uint32_t kErrAccessDenied = 5;
constexpr uint32_t kErrInvalidHandle = 6;
constexpr uint32_t kErrNotEnoughMemory = 8;
constexpr uint32_t kErrNotSameDevice = 17;
constexpr uint32_t kErrNoMoreFiles = 18;
constexpr uint32_t kErrWriteProtect = 19;
constexpr uint32_t kErrSharingViolation = 32;
constexpr uint32_t kErrHandleEof = 38;
constexpr uint32_t kErrNotSupported = 50;
constexpr uint32_t kErrFileExists = 80;
constexpr uint32_t kErrInvalidParam = 87;
constexpr uint32_t kErrDiskFull = 112;
constexpr uint32_t kErrCallNotImplemented = 120;
constexpr uint32_t kErrInsufficientBuffer = 122;
constexpr uint32_t kErrInvalidName = 123;
constexpr uint32_t kErrNegativeSeek = 131;
constexpr uint32_t kErrDirNotEmpty = 145;
constexpr uint32_t kErrBadPathname = 161;
constexpr uint32_t kErrAlreadyExists = 183;
constexpr uint32_t kErrMoreData = 234;
constexpr uint32_t kErrDirectory = 267;
constexpr uint32_t kErrMrMidNotFound = 317;
constexpr uint32_t kErrIoPending = 997;
constexpr uint32_t kErrUnableToRemoveReplaced = 1175;
constexpr uint32_t kErrUnableToMoveReplacement = 1176;
constexpr uint32_t kErrUnableToMoveReplacement2 = 1177;

// NTSTATUS values (ntstatus.h).
constexpr uint32_t kStatusSuccess = 0x00000000u;
constexpr uint32_t kStatusPending = 0x00000103u;
constexpr uint32_t kStatusBufferOverflow = 0x80000005u;
constexpr uint32_t kStatusNoMoreFiles = 0x80000006u;
constexpr uint32_t kStatusNotImplemented = 0xC0000002u;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
constexpr uint32_t kStatusInvalidParam = 0xC000000Du;
constexpr uint32_t kStatusNoSuchFile = 0xC000000Fu;
constexpr uint32_t kStatusEndOfFile = 0xC0000011u;
constexpr uint32_t kStatusNoMemory = 0xC0000017u;
constexpr uint32_t kStatusAccessDenied = 0xC0000022u;
constexpr uint32_t kStatusBufferTooSmall = 0xC0000023u;
constexpr uint32_t kStatusObjectNameInvalid = 0xC0000033u;
constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034u;
constexpr uint32_t kStatusObjectNameCollision = 0xC0000035u;
constexpr uint32_t kStatusObjectPathInvalid = 0xC0000039u;
constexpr uint32_t kStatusObjectPathNotFound = 0xC000003Au;
constexpr uint32_t kStatusSharingViolation = 0xC0000043u;
constexpr uint32_t kStatusDeletePending = 0xC0000056u;
constexpr uint32_t kStatusDiskFull = 0xC000007Fu;
constexpr uint32_t kStatusMediaWriteProtected = 0xC00000A2u;
constexpr uint32_t kStatusFileIsADirectory = 0xC00000BAu;
constexpr uint32_t kStatusNotSupported = 0xC00000BBu;
constexpr uint32_t kStatusDirectoryNotEmpty = 0xC0000101u;
constexpr uint32_t kStatusNotADirectory = 0xC0000103u;
constexpr uint32_t kStatusCannotDelete = 0xC0000121u;

constexpr uint32_t kMoveFileReplaceExisting = 0x1u;

// POSIX errno values carried in the low 16 bits of SCE_ERROR_ERRNO_* (0x8001xxxx).
constexpr int kSceEnoent = 2;
constexpr int kSceEexist = 17;

inline int sce_errno(int rc) { return static_cast<int>(static_cast<uint32_t>(rc) & 0xFFFFu); }

inline uint32_t sce_err_to_win32(int rc) {
    switch (sce_errno(rc)) {
        case 2: return kErrFileNotFound;      // ENOENT
        case 9: return kErrInvalidHandle;     // EBADF
        case 12: return kErrNotEnoughMemory;  // ENOMEM
        case 13: return kErrAccessDenied;     // EACCES
        case 16: return kErrSharingViolation; // EBUSY
        case 17: return kErrAlreadyExists;    // EEXIST
        case 18: return kErrNotSameDevice;    // EXDEV
        case 20: return kErrPathNotFound;     // ENOTDIR
        case 21: return kErrAccessDenied;     // EISDIR
        case 22: return kErrInvalidParam;     // EINVAL
        case 24: return kErrNotEnoughMemory;  // EMFILE
        case 28: return kErrDiskFull;         // ENOSPC
        case 30: return kErrWriteProtect;     // EROFS
        case 36:
        case 91: return kErrInvalidName;      // ENAMETOOLONG
        case 39:
        case 66: return kErrDirNotEmpty;      // ENOTEMPTY
        case 78:
        case 88: return kErrNotSupported;     // ENOSYS
        default: return kErrAccessDenied;
    }
}

// RtlNtStatusToDosError for the statuses the shim and CoreLib produce.
inline uint32_t nt_status_to_dos_error(uint32_t status) {
    switch (status) {
        case kStatusSuccess: return kErrSuccess;
        case kStatusPending: return kErrIoPending;
        case kStatusBufferOverflow: return kErrMoreData;
        case kStatusNoMoreFiles: return kErrNoMoreFiles;
        case kStatusNotImplemented: return kErrCallNotImplemented;
        case kStatusInvalidHandle: return kErrInvalidHandle;
        case kStatusInvalidParam: return kErrInvalidParam;
        case kStatusNoSuchFile: return kErrFileNotFound;
        case kStatusEndOfFile: return kErrHandleEof;
        case kStatusNoMemory: return kErrNotEnoughMemory;
        case kStatusAccessDenied: return kErrAccessDenied;
        case kStatusBufferTooSmall: return kErrInsufficientBuffer;
        case kStatusObjectNameInvalid: return kErrInvalidName;
        case kStatusObjectNameNotFound: return kErrFileNotFound;
        case kStatusObjectNameCollision: return kErrAlreadyExists;
        case kStatusObjectPathInvalid: return kErrBadPathname;
        case kStatusObjectPathNotFound: return kErrPathNotFound;
        case kStatusSharingViolation: return kErrSharingViolation;
        case kStatusDeletePending: return kErrAccessDenied;
        case kStatusDiskFull: return kErrDiskFull;
        case kStatusMediaWriteProtected: return kErrWriteProtect;
        case kStatusFileIsADirectory: return kErrAccessDenied;
        case kStatusNotSupported: return kErrNotSupported;
        case kStatusDirectoryNotEmpty: return kErrDirNotEmpty;
        case kStatusNotADirectory: return kErrDirectory;
        case kStatusCannotDelete: return kErrAccessDenied;
        default: break;
    }
    // HRESULT_FROM_WIN32-style status (FACILITY_NTWIN32): the Win32 code is the low word.
    if ((status & 0xFFFF0000u) == 0xC0070000u || (status & 0xFFFF0000u) == 0x80070000u) return status & 0xFFFFu;
    return kErrMrMidNotFound;
}

inline unsigned char ascii_lower(unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c; }

inline bool equal_ci(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (ascii_lower(static_cast<unsigned char>(a[i])) != ascii_lower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

namespace detail {
inline bool match_from(const char* pat, const char* str) {
    const char* star = nullptr;
    const char* ss = str;
    while (*str) {
        if (*pat == '*') {
            star = pat++;
            ss = str;
        } else if (*pat == '?' || ascii_lower(static_cast<unsigned char>(*pat)) == ascii_lower(static_cast<unsigned char>(*str))) {
            ++pat;
            ++str;
        } else if (star) {
            pat = star + 1;
            str = ++ss;
        } else {
            return false;
        }
    }
    while (*pat == '*') ++pat;
    return *pat == '\0';
}
}  // namespace detail

// FindFirstFile pattern match, case-insensitive. Like Win32, "*.*" matches every name, and a
// trailing ".*" (as in "save.*") also matches the name with no extension at all.
inline bool wildcard_match_ci(const char* pat, const char* str) {
    if (!pat || !str) return false;
    if (std::strcmp(pat, "*.*") == 0) return true;
    if (detail::match_from(pat, str)) return true;
    size_t n = std::strlen(pat);
    if (n >= 2 && pat[n - 2] == '.' && pat[n - 1] == '*' && std::strchr(str, '.') == nullptr) {
        std::string head(pat, n - 2);
        return detail::match_from(head.c_str(), str);
    }
    return false;
}

// Splits a FindFirstFile argument into the directory to open and the pattern.
// "ux0:data/*.sav" -> ("ux0:data", "*.sav"); "ux0:*" -> ("ux0:/", "*"); "/foo" -> ("/", "foo");
// "foo" -> ("app0:/", "foo").
inline void split_find_path(const std::string& full, std::string& dir, std::string& pat) {
    size_t slash = full.find_last_of('/');
    if (slash == std::string::npos) {
        size_t colon = full.find(':');
        if (colon != std::string::npos) {
            dir = full.substr(0, colon + 1) + "/";
            pat = full.substr(colon + 1);
        } else {
            dir = "app0:/";
            pat = full;
        }
    } else if (slash == 0) {
        dir = "/";
        pat = full.substr(1);
    } else {
        dir = full.substr(0, slash);
        if (dir.back() == ':') dir.push_back('/');
        pat = full.substr(slash + 1);
    }
    if (pat.empty()) pat = "*";
}

// Parent directory of a path, or "" when it has none ("ux0:a" / "ux0:/a" -> "ux0:/").
inline std::string parent_dir(const std::string& path) {
    std::string p = path;
    while (p.size() > 1 && p.back() == '/' && p[p.size() - 2] != ':') p.pop_back();
    size_t slash = p.find_last_of('/');
    size_t colon = p.find(':');
    if (slash == std::string::npos || (colon != std::string::npos && slash == colon + 1)) {
        if (colon == std::string::npos || colon + 1 >= p.size()) return {};
        return p.substr(0, colon + 1) + "/";
    }
    if (slash == 0) return "/";
    return p.substr(0, slash);
}

// Field layout of SceDateTime (psp2common/types.h); stat times are UTC.
struct DateTime {
    uint16_t year;
    uint16_t month;
    uint16_t day;
    uint16_t hour;
    uint16_t minute;
    uint16_t second;
    uint32_t microsecond;
};

// FILETIME (100 ns ticks since 1601-01-01 UTC) for a calendar time; 0 for an unset or invalid one.
inline int64_t datetime_to_filetime(const DateTime& t) {
    if (t.year < 1601 || t.month < 1 || t.month > 12 || t.day < 1 || t.day > 31 || t.hour > 23 || t.minute > 59 ||
        t.second > 60 || t.microsecond > 999999u)
        return 0;
    // Days from 1970-01-01 (Howard Hinnant's days_from_civil).
    int64_t y = static_cast<int64_t>(t.year) - (t.month <= 2 ? 1 : 0);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t mp = (static_cast<int64_t>(t.month) + 9) % 12;
    int64_t doy = (153 * mp + 2) / 5 + static_cast<int64_t>(t.day) - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days_since_1970 = era * 146097 + doe - 719468;
    constexpr int64_t kDays1601To1970 = 134774;
    int64_t secs = (days_since_1970 + kDays1601To1970) * 86400 + static_cast<int64_t>(t.hour) * 3600 +
                   static_cast<int64_t>(t.minute) * 60 + static_cast<int64_t>(t.second);
    return secs * 10000000LL + static_cast<int64_t>(t.microsecond) * 10;
}

template <class SceDateTimeT>
inline int64_t sce_datetime_to_filetime(const SceDateTimeT& t) {
    DateTime d{static_cast<uint16_t>(t.year),   static_cast<uint16_t>(t.month),  static_cast<uint16_t>(t.day),
               static_cast<uint16_t>(t.hour),   static_cast<uint16_t>(t.minute), static_cast<uint16_t>(t.second),
               static_cast<uint32_t>(t.microsecond)};
    return datetime_to_filetime(d);
}

constexpr uint32_t kFileAttrDirectory = 0x10u;
constexpr uint32_t kFileAttrNormal = 0x80u;

struct DirEntry {
    std::string name;
    int64_t size = 0;
    bool is_dir = false;
    int64_t creation_time = 0;  // FILETIME
    int64_t access_time = 0;
    int64_t write_time = 0;
};

inline std::u16string utf8_to_utf16(const std::string& s) {
    std::u16string out;
    out.reserve(s.size());
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = 0;
        uint8_t c = p[i];
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1Fu) << 6) | (p[i + 1] & 0x3Fu);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0Fu) << 12) | ((p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((c & 0x07u) << 18) | ((p[i + 1] & 0x3Fu) << 12) | ((p[i + 2] & 0x3Fu) << 6) | (p[i + 3] & 0x3Fu);
            i += 4;
        } else {
            cp = 0xFFFD;
            i += 1;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        }
    }
    return out;
}

// FILE_FULL_DIR_INFORMATION (FileFullDirectoryInformation, class 2).
struct FileFullDirInfo {
    uint32_t next_entry_offset;
    uint32_t file_index;
    int64_t creation_time;
    int64_t last_access_time;
    int64_t last_write_time;
    int64_t change_time;
    int64_t end_of_file;
    int64_t allocation_size;
    int32_t file_attributes;
    uint32_t file_name_length;
    uint32_t ea_size;
    uint16_t file_name[1];
};
static_assert(sizeof(FileFullDirInfo) == 72, "FileFullDirInfo size mismatch");
constexpr uint32_t kFullDirInfoHeader = static_cast<uint32_t>(offsetof(FileFullDirInfo, file_name));

// NtQueryDirectoryFile's buffer fill: packs entries from `cursor` into buf[0, length), 8-byte
// aligned and chained by next_entry_offset. Returns STATUS_SUCCESS with *written = bytes used
// (the end of the last entry), STATUS_NO_MORE_FILES when nothing is left, or
// STATUS_BUFFER_OVERFLOW when not even the next entry fits. `cursor` advances past what was packed.
inline uint32_t pack_full_dir_info(const std::vector<DirEntry>& entries, size_t& cursor, uint8_t* buf, uint32_t length,
                                   bool single, uint32_t* written) {
    *written = 0;
    if (cursor >= entries.size()) return kStatusNoMoreFiles;
    uint32_t offset = 0;
    uint32_t used = 0;
    FileFullDirInfo* prev = nullptr;
    while (cursor < entries.size()) {
        const DirEntry& de = entries[cursor];
        std::u16string u16 = utf8_to_utf16(de.name);
        uint32_t name_bytes = static_cast<uint32_t>(u16.size() * 2);
        uint32_t entry_size = kFullDirInfoHeader + name_bytes;
        if (offset > length || entry_size > length - offset) {
            if (!prev) return kStatusBufferOverflow;
            break;
        }
        auto* info = reinterpret_cast<FileFullDirInfo*>(buf + offset);
        std::memset(info, 0, kFullDirInfoHeader);
        info->file_index = static_cast<uint32_t>(cursor);
        info->creation_time = de.creation_time;
        info->last_access_time = de.access_time;
        info->last_write_time = de.write_time;
        info->change_time = de.write_time;
        info->end_of_file = de.is_dir ? 0 : de.size;
        info->allocation_size = info->end_of_file;
        info->file_attributes = static_cast<int32_t>(de.is_dir ? kFileAttrDirectory : kFileAttrNormal);
        info->file_name_length = name_bytes;
        if (name_bytes > 0) std::memcpy(info->file_name, u16.data(), name_bytes);
        if (prev) prev->next_entry_offset = offset - static_cast<uint32_t>(reinterpret_cast<uint8_t*>(prev) - buf);
        prev = info;
        ++cursor;
        used = offset + entry_size;
        offset += (entry_size + 7u) & ~7u;
        if (single) break;
    }
    *written = used;
    return kStatusSuccess;
}

// --- MoveFileEx / ReplaceFile over a filesystem ---------------------------------------------
//
// Fs provides, with SCE-style results (>= 0 ok, < 0 an SCE_ERROR_ERRNO_* code):
//   int stat(const std::string& path, bool* is_dir);
//   int remove(const std::string& path);
//   int rename(const std::string& from, const std::string& to);   // fails if `to` exists
// The Vita's filesystems are case-insensitive, so paths are compared that way.

// Win32 error for a failed lookup of `path`: a missing parent is ERROR_PATH_NOT_FOUND.
template <class Fs>
uint32_t lookup_error(Fs& fs, const std::string& path, int rc) {
    if (sce_errno(rc) != kSceEnoent) return sce_err_to_win32(rc);
    std::string parent = parent_dir(path);
    if (parent.empty()) return kErrFileNotFound;
    bool is_dir = false;
    if (fs.stat(parent, &is_dir) < 0 || !is_dir) return kErrPathNotFound;
    return kErrFileNotFound;
}

// Parks `path` under a free sibling name while it is replaced. Optimistically renames to
// `path + ".radical-replace"` without a speculative stat, falling back to numbered suffixes
// only on EEXIST (e.g. a leftover parking file from an interrupted replace).
template <class Fs>
int rename_aside(Fs& fs, const std::string& path, std::string& aside_out) {
    for (int i = 0; i < 1000; ++i) {
        std::string cand = path + ".radical-replace" + (i ? std::to_string(i) : std::string());
        int rc = fs.rename(path, cand);
        if (rc >= 0) {
            aside_out = std::move(cand);
            return 0;
        }
        if (sce_errno(rc) != kSceEexist) return rc;
    }
    std::string last = path + ".radical-replace-last";
    int rc = fs.rename(path, last);
    if (rc >= 0) aside_out = std::move(last);
    return rc;
}

// MoveFileExW(src, dst, flags). Returns a Win32 error code (0 on success). An existing `dst`
// is replaced only with MOVEFILE_REPLACE_EXISTING and only after `src` is known to exist: it is
// parked under a sibling name, `src` renamed into place, and restored if that rename fails.
template <class Fs>
uint32_t move_file(Fs& fs, const std::string& src, const std::string& dst, uint32_t flags) {
    if (src.empty() || dst.empty()) return kErrInvalidParam;
    if (equal_ci(src, dst)) {
        bool src_dir = false;
        int rc = fs.stat(src, &src_dir);
        if (rc < 0) return lookup_error(fs, src, rc);
        if (src == dst) return kErrSuccess;
        rc = fs.rename(src, dst);  // case-only rename
        return rc < 0 ? sce_err_to_win32(rc) : kErrSuccess;
    }
    // Fast path: sceIoRename refuses to overwrite an existing destination (EEXIST), so a direct
    // rename handles non-overwriting moves in 1 syscall instead of stat(src)+stat(dst)+rename.
    int rc = fs.rename(src, dst);
    if (rc >= 0) return kErrSuccess;

    bool src_dir = false;
    int src_rc = fs.stat(src, &src_dir);
    if (src_rc < 0) return lookup_error(fs, src, src_rc);
    if (sce_errno(rc) != kSceEexist) return lookup_error(fs, dst, rc);

    if (!(flags & kMoveFileReplaceExisting)) return kErrAlreadyExists;
    bool dst_dir = false;
    int drc = fs.stat(dst, &dst_dir);
    if (drc >= 0 && (dst_dir || src_dir)) return kErrAccessDenied;
    std::string aside;
    rc = rename_aside(fs, dst, aside);
    if (rc < 0) return sce_err_to_win32(rc);
    rc = fs.rename(src, dst);
    if (rc < 0) {
        fs.rename(aside, dst);
        return sce_err_to_win32(rc);
    }
    fs.remove(aside);
    return kErrSuccess;
}

// ReplaceFileW(target, replacement, backup). Returns a Win32 error code (0 on success), with
// Win32's guarantees: ERROR_UNABLE_TO_REMOVE_REPLACED leaves both files untouched,
// ERROR_UNABLE_TO_MOVE_REPLACEMENT restores `target` under its own name, and
// ERROR_UNABLE_TO_MOVE_REPLACEMENT_2 leaves it under the backup (or parking) name.
// Note: Vita's ux0: sceIoRename rejects overwriting an existing file with EEXIST (0x80010011),
// so parking `target` before moving `repl` into place is required for crash safety.
template <class Fs>
uint32_t replace_file(Fs& fs, const std::string& target, const std::string& repl, const std::string& backup) {
    if (target.empty() || repl.empty()) return kErrInvalidParam;
    bool is_dir = false;
    int rc = fs.stat(repl, &is_dir);
    if (rc < 0) return lookup_error(fs, repl, rc);
    if (is_dir) return kErrAccessDenied;
    rc = fs.stat(target, &is_dir);
    if (rc < 0) return lookup_error(fs, target, rc);
    if (is_dir) return kErrAccessDenied;
    if (equal_ci(target, repl)) return kErrSharingViolation;

    std::string aside;
    if (!backup.empty()) {
        if (equal_ci(backup, target) || equal_ci(backup, repl)) return kErrUnableToRemoveReplaced;
        // Remove any prior backup directly (ENOENT is fine; a directory or locked file fails).
        int rrc = fs.remove(backup);
        if (rrc < 0 && sce_errno(rrc) != kSceEnoent) return kErrUnableToRemoveReplaced;
        if (fs.rename(target, backup) < 0) return kErrUnableToRemoveReplaced;
        aside = backup;
    } else {
        if (rename_aside(fs, target, aside) < 0) return kErrUnableToRemoveReplaced;
    }
    if (fs.rename(repl, target) < 0) {
        if (fs.rename(aside, target) >= 0) return kErrUnableToMoveReplacement;
        return kErrUnableToMoveReplacement2;
    }
    if (backup.empty()) fs.remove(aside);
    return kErrSuccess;
}

}  // namespace radical::win32shim
