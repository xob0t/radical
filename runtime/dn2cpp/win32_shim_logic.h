// Platform-independent pieces of the PS Vita Win32/NT shim (dn2cpp_win32_vita_shim.cpp):
// error mapping, wildcard matching, FILETIME conversion, FILE_FULL_DIR_INFORMATION packing,
// stat caching, clean-directory tracking, and the MoveFileEx / ReplaceFile sequences over an
// abstract filesystem. Header-only so tests/core/win32_shim_logic_test.cpp runs them on the PC
// host against a fake filesystem. MIT License.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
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
constexpr uint32_t kStatusDataError = 0xC000003Eu;
constexpr uint32_t kStatusSharingViolation = 0xC0000043u;
constexpr uint32_t kStatusDeletePending = 0xC0000056u;
constexpr uint32_t kStatusDiskFull = 0xC000007Fu;
constexpr uint32_t kStatusMediaWriteProtected = 0xC00000A2u;
constexpr uint32_t kStatusFileIsADirectory = 0xC00000BAu;
constexpr uint32_t kStatusNotSupported = 0xC00000BBu;
constexpr uint32_t kStatusDirectoryNotEmpty = 0xC0000101u;
constexpr uint32_t kStatusNotADirectory = 0xC0000103u;
constexpr uint32_t kStatusCannotDelete = 0xC0000121u;
constexpr uint32_t kStatusInvalidBufferSize = 0xC0000206u;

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
        case 66:
        case 90: return kErrDirNotEmpty;      // ENOTEMPTY (newlib uses 90)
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
// "foo" opens the console's default directory.
inline void split_find_path(const std::string& full, std::string& dir, std::string& pat) {
    size_t slash = full.find_last_of('/');
    if (slash == std::string::npos) {
        size_t colon = full.find(':');
        if (colon != std::string::npos) {
            dir = full.substr(0, colon + 1) + "/";
            pat = full.substr(colon + 1);
        } else {
#ifdef __SWITCH__
            dir = ".";
#else
            dir = "app0:/";
#endif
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

// Basename of a path after the last '/' or ':', stripping trailing slashes (matches parent_dir).
inline std::string base_name(const std::string& path) {
    std::string p = path;
    while (p.size() > 1 && p.back() == '/' && p[p.size() - 2] != ':') p.pop_back();
    size_t sep = p.find_last_of("/:");
    if (sep == std::string::npos) return p;
    return p.substr(sep + 1);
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
//   bool list_dir(const std::string& dir, std::vector<DirEntry>& out);  // for recover_replace_path / delete_file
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

// Empirically verified on PS Vita's ux0: (FAT/exFAT) that sceIoRename fails with EEXIST
// (0x80010011) instead of overwriting an existing destination. Other Vita mount points
// (uma0:, imc0:, savedata0:, host0:, etc.) are not assumed to share this guarantee, so the
// 1-syscall optimistic rename fast path in move_file() is restricted to ux0: paths.
inline bool is_ux0_path(const std::string& path) {
    return path.size() >= 4 && equal_ci(path.substr(0, 4), "ux0:");
}

constexpr const char* kReplaceAsideSuffix = ".radical-replace";

inline std::string ascii_lower_str(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(ascii_lower(static_cast<unsigned char>(c)));
    return out;
}

inline std::string join_dir_entry(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (dir.back() == '/' || dir.back() == ':') return dir + name;
    return dir + "/" + name;
}

// Recognizes parking files created by rename_aside():
//   `<base>.radical-replace`        (rank 0)
//   `<base>.radical-replace<N>`     (rank N, 1..999999)
//   `<base>.radical-replace-last`   (rank 1000000)
// Matched case-insensitively on the basename component only; rejects an empty `<base>`.
inline bool parse_replace_aside(const std::string& name, std::string& base_out, int* rank_out = nullptr) {
    const size_t sep = name.find_last_of("/:");
    const size_t start = (sep == std::string::npos) ? 0 : sep + 1;
    const size_t suf_len = std::strlen(kReplaceAsideSuffix);
    if (name.size() <= start + suf_len) return false;
    for (size_t pos = name.size() - suf_len; pos > start; --pos) {
        bool match = true;
        for (size_t j = 0; j < suf_len; ++j) {
            if (ascii_lower(static_cast<unsigned char>(name[pos + j])) !=
                static_cast<unsigned char>(kReplaceAsideSuffix[j])) {
                match = false;
                break;
            }
        }
        if (!match) continue;
        const size_t tail = pos + suf_len;
        if (tail == name.size()) {
            base_out = name.substr(0, pos);
            if (rank_out) *rank_out = 0;
            return true;
        }
        const std::string rest = name.substr(tail);
        if (equal_ci(rest, "-last")) {
            base_out = name.substr(0, pos);
            if (rank_out) *rank_out = 1000000;
            return true;
        }
        int rank = 0;
        bool all_digits = !rest.empty();
        for (char c : rest) {
            if (c < '0' || c > '9') {
                all_digits = false;
                break;
            }
            if (rank < 999999) rank = rank * 10 + (c - '0');
        }
        if (all_digits) {
            base_out = name.substr(0, pos);
            if (rank_out) *rank_out = rank;
            return true;
        }
    }
    return false;
}

struct RecoverStats {
    size_t restored = 0;  // missing targets restored from a .radical-replace* parking file
    size_t removed = 0;   // stale .radical-replace* leftovers deleted
};

// Recovers or cleans all `.radical-replace*` leftovers in `dir` given its directory listing
// `entries` (updated in-place so recovered targets appear under their real name and deleted
// leftovers disappear). Does zero syscalls when no `.radical-replace*` file is present.
template <class Fs>
RecoverStats recover_replace_dir(Fs& fs, const std::string& dir, std::vector<DirEntry>& entries);

// Single-path recovery for a missing file lookup (ENOENT): scans the parent directory for `path`
// and its `.radical-replace*` siblings and runs recover_replace_dir() on them, picking the
// highest-ranked leftover (e.g. `-last`, `2`, `1`, ``) when stacked leftovers exist and cleaning
// older/stale ones without touching unrelated files. Returns true iff `path` was restored.
template <class Fs>
bool recover_replace_path(Fs& fs, const std::string& path, bool* dir_clean_out = nullptr) {
    if (dir_clean_out) *dir_clean_out = false;
    if (path.empty()) return false;
    std::string dummy;
    if (parse_replace_aside(path, dummy)) return false;
    const std::string parent = parent_dir(path);
    const std::string name = base_name(path);
    if (parent.empty() || name.empty()) return false;
    std::vector<DirEntry> entries;
    if (!fs.list_dir(parent, entries)) return false;
    bool any_aside_in_dir = false;
    std::vector<DirEntry> target_entries;
    for (DirEntry& de : entries) {
        std::string base;
        const bool is_aside = !de.is_dir && parse_replace_aside(de.name, base);
        if (is_aside) any_aside_in_dir = true;
        if (equal_ci(de.name, name) || (is_aside && equal_ci(base, name))) {
            target_entries.push_back(std::move(de));
        }
    }
    if (!any_aside_in_dir) {
        if (dir_clean_out) *dir_clean_out = true;
        return false;
    }
    return recover_replace_dir(fs, parent, target_entries).restored > 0;
}

// Removes any `<path>.radical-replace*` leftovers in `path`'s parent directory so a deliberately
// deleted file cannot later resurrect from a stale parking aside. Returns the count removed.
template <class Fs>
size_t remove_replace_asides(Fs& fs, const std::string& path) {
    if (path.empty()) return 0;
    std::string dummy;
    if (parse_replace_aside(path, dummy)) return 0;
    const std::string parent = parent_dir(path);
    const std::string name = base_name(path);
    if (parent.empty() || name.empty()) return 0;
    std::vector<DirEntry> entries;
    if (!fs.list_dir(parent, entries)) return 0;
    size_t removed = 0;
    for (const DirEntry& de : entries) {
        if (de.is_dir) continue;
        std::string base;
        if (parse_replace_aside(de.name, base) && equal_ci(base, name)) {
            if (fs.remove(join_dir_entry(parent, de.name)) >= 0) ++removed;
        }
    }
    return removed;
}

// DeleteFileW(path). Returns a Win32 error code (0 on success). Also deletes any
// `<path>.radical-replace*` parking leftovers so a deliberately deleted file cannot come back from
// a stale aside on a subsequent lookup or startup sweep.
template <class Fs>
uint32_t delete_file(Fs& fs, const std::string& path, bool skip_aside_scan = false, bool known_file = false) {
    if (path.empty()) return kErrPathNotFound;
    if (known_file) {
        int rc = fs.remove(path);
        if (rc >= 0) {
            if (!skip_aside_scan) remove_replace_asides(fs, path);
            return kErrSuccess;
        }
        if (!skip_aside_scan && sce_errno(rc) == kSceEnoent && remove_replace_asides(fs, path) > 0) return kErrSuccess;
        return lookup_error(fs, path, rc);
    }
    bool is_dir = false;
    int rc = fs.stat(path, &is_dir);
    if (rc >= 0 && is_dir) return kErrAccessDenied;
    if (rc >= 0) {
        rc = fs.remove(path);
        if (rc < 0) return lookup_error(fs, path, rc);
        if (!skip_aside_scan) remove_replace_asides(fs, path);
        return kErrSuccess;
    }
    if (!skip_aside_scan && sce_errno(rc) == kSceEnoent && remove_replace_asides(fs, path) > 0) return kErrSuccess;
    return lookup_error(fs, path, rc);
}

template <class Fs>
RecoverStats recover_replace_dir(Fs& fs, const std::string& dir, std::vector<DirEntry>& entries) {
    RecoverStats stats;
    struct AsideItem {
        size_t idx;
        std::string base;
        int rank;
    };
    bool any_aside = false;
    for (const DirEntry& de : entries) {
        std::string base;
        if (!de.is_dir && parse_replace_aside(de.name, base)) {
            any_aside = true;
            break;
        }
    }
    if (!any_aside) return stats;

    std::unordered_set<std::string> existing;
    existing.reserve(entries.size());
    std::map<std::string, std::vector<AsideItem>> groups;
    for (size_t i = 0; i < entries.size(); ++i) {
        const DirEntry& de = entries[i];
        std::string base;
        int rank = 0;
        if (!de.is_dir && parse_replace_aside(de.name, base, &rank)) {
            groups[ascii_lower_str(base)].push_back(AsideItem{i, std::move(base), rank});
        } else {
            existing.insert(ascii_lower_str(de.name));
        }
    }

    std::vector<uint8_t> drop(entries.size(), 0);
    for (auto& kv : groups) {
        const std::string& lower_base = kv.first;
        std::vector<AsideItem>& group = kv.second;
        // Highest rank first: rename_aside() tries "", "1", "2", ..., "-last" in order, so a
        // higher-ranked leftover is the most recently parked target.
        std::sort(group.begin(), group.end(), [](const AsideItem& a, const AsideItem& b) { return a.rank > b.rank; });

        bool target_exists = existing.count(lower_base) != 0;
        const size_t prev_restored = stats.restored;
        if (!target_exists) {
            for (size_t j = 0; j < group.size(); ++j) {
                const size_t idx = group[j].idx;
                const std::string target_path = join_dir_entry(dir, group[j].base);
                if (!is_ux0_path(target_path)) {
                    bool is_dir = false;
                    if (fs.stat(target_path, &is_dir) >= 0) {
                        target_exists = true;
                        break;
                    }
                }
                int rc = fs.rename(join_dir_entry(dir, entries[idx].name), target_path);
                if (rc >= 0) {
                    entries[idx].name = group[j].base;
                    stats.restored++;
                    target_exists = true;
                    for (size_t k = 0; k < group.size(); ++k) {
                        if (k == j) continue;
                        const size_t kidx = group[k].idx;
                        int rrc = fs.remove(join_dir_entry(dir, entries[kidx].name));
                        if (rrc >= 0 || sce_errno(rrc) == kSceEnoent) {
                            drop[kidx] = 1;
                            if (rrc >= 0) stats.removed++;
                        }
                    }
                    break;
                }
                if (sce_errno(rc) == kSceEexist) {
                    target_exists = true;
                    break;
                }
                if (sce_errno(rc) == kSceEnoent) {
                    drop[idx] = 1;
                    continue;
                }
                // Unexpected failure (e.g. EACCES / EROFS): preserve remaining leftovers.
                break;
            }
        }
        if (target_exists && stats.restored == prev_restored) {
            for (const AsideItem& item : group) {
                if (drop[item.idx]) continue;
                int rrc = fs.remove(join_dir_entry(dir, entries[item.idx].name));
                if (rrc >= 0 || sce_errno(rrc) == kSceEnoent) {
                    drop[item.idx] = 1;
                    if (rrc >= 0) stats.removed++;
                }
            }
        }
    }

    size_t write = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!drop[i]) {
            if (write != i) entries[write] = std::move(entries[i]);
            ++write;
        }
    }
    entries.resize(write);
    return stats;
}

// Parks `path` under a free sibling name while it is replaced. Optimistically renames to
// `path + ".radical-replace"` without a speculative stat, falling back to numbered suffixes
// only on EEXIST (e.g. a leftover parking file from an interrupted replace).
template <class Fs>
int rename_aside(Fs& fs, const std::string& path, std::string& aside_out) {
    const bool safe_optimistic = is_ux0_path(path);
    for (int i = 0; i < 1000; ++i) {
        std::string cand = path + kReplaceAsideSuffix + (i ? std::to_string(i) : std::string());
        if (!safe_optimistic) {
            bool is_dir = false;
            if (fs.stat(cand, &is_dir) >= 0) continue;
        }
        int rc = fs.rename(path, cand);
        if (rc >= 0) {
            aside_out = std::move(cand);
            return 0;
        }
        if (sce_errno(rc) != kSceEexist) return rc;
    }
    std::string last = path + kReplaceAsideSuffix + "-last";
    int rc = fs.rename(path, last);
    if (rc >= 0) aside_out = std::move(last);
    return rc;
}

// MoveFileExW(src, dst, flags). Returns a Win32 error code (0 on success). An existing `dst`
// is replaced only with MOVEFILE_REPLACE_EXISTING and only after `src` is known to exist: it is
// parked under a sibling name, `src` renamed into place, and restored if that rename fails.
template <class Fs>
uint32_t move_file(Fs& fs, const std::string& src, const std::string& dst, uint32_t flags, bool* aside_left = nullptr,
                   bool known_src_file = false, bool known_dst_file = false, std::string* aside_used = nullptr) {
    if (aside_left) *aside_left = false;
    if (aside_used) aside_used->clear();
    if (src.empty() || dst.empty()) return kErrInvalidParam;
    if (equal_ci(src, dst)) {
        if (!known_src_file) {
            bool src_dir = false;
            int rc = fs.stat(src, &src_dir);
            if (rc < 0) return lookup_error(fs, src, rc);
        }
        if (src == dst) return kErrSuccess;
        int rc = fs.rename(src, dst);  // case-only rename
        return rc < 0 ? sce_err_to_win32(rc) : kErrSuccess;
    }

    bool src_dir = false;
    bool dst_dir = false;
    if (is_ux0_path(src) && is_ux0_path(dst)) {
        // Fast path (confirmed empirically on Vita ux0: only): sceIoRename fails with EEXIST
        // instead of overwriting an existing destination, so a direct rename handles
        // non-overwriting moves in 1 syscall instead of stat(src)+stat(dst)+rename.
        int rc = fs.rename(src, dst);
        if (rc >= 0) return kErrSuccess;

        if (!known_src_file || sce_errno(rc) != kSceEexist) {
            int src_rc = fs.stat(src, &src_dir);
            if (src_rc < 0) return lookup_error(fs, src, src_rc);
            if (sce_errno(rc) != kSceEexist) return lookup_error(fs, dst, rc);
        }

        if (!(flags & kMoveFileReplaceExisting)) return kErrAlreadyExists;
        if (!known_dst_file) {
            int drc = fs.stat(dst, &dst_dir);
            if (drc >= 0 && (dst_dir || src_dir)) return kErrAccessDenied;
        } else if (src_dir) {
            return kErrAccessDenied;
        }
    } else {
        // Non-ux0: mount points are not assumed to refuse overwriting on rename; stat both ends
        // first so MOVEFILE_REPLACE_EXISTING=0 and directory checks cannot be bypassed.
        int src_rc = fs.stat(src, &src_dir);
        if (src_rc < 0) return lookup_error(fs, src, src_rc);
        int drc = fs.stat(dst, &dst_dir);
        if (drc < 0) {
            if (sce_errno(drc) != kSceEnoent) return sce_err_to_win32(drc);
            int rc = fs.rename(src, dst);
            return rc < 0 ? lookup_error(fs, dst, rc) : kErrSuccess;
        }
        if (!(flags & kMoveFileReplaceExisting)) return kErrAlreadyExists;
        if (dst_dir || src_dir) return kErrAccessDenied;
    }

    std::string aside;
    int rc = rename_aside(fs, dst, aside);
    if (rc < 0) return sce_err_to_win32(rc);
    if (aside_used) *aside_used = aside;
    rc = fs.rename(src, dst);
    if (rc < 0) {
        if (fs.rename(aside, dst) < 0 && aside_left) *aside_left = true;
        return sce_err_to_win32(rc);
    }
    if (fs.remove(aside) < 0 && aside_left) *aside_left = true;
    return kErrSuccess;
}

// ReplaceFileW(target, replacement, backup). Returns a Win32 error code (0 on success), with
// Win32's guarantees: ERROR_UNABLE_TO_REMOVE_REPLACED leaves both files untouched,
// ERROR_UNABLE_TO_MOVE_REPLACEMENT restores `target` under its own name, and
// ERROR_UNABLE_TO_MOVE_REPLACEMENT_2 leaves it under the backup (or parking) name.
// Note: Vita's ux0: sceIoRename rejects overwriting an existing file with EEXIST (0x80010011),
// so parking `target` before moving `repl` into place is required for crash safety.
// When `known_target_file` / `known_repl_file` are true (from a coherent stat cache), the
// upfront stat checks are skipped while keeping identical crash-safe parking and error rollback.
template <class Fs>
uint32_t replace_file(Fs& fs, const std::string& target, const std::string& repl, const std::string& backup,
                      bool* aside_left = nullptr, bool known_target_file = false, bool known_repl_file = false,
                      std::string* aside_used = nullptr) {
    if (aside_left) *aside_left = false;
    if (aside_used) aside_used->clear();
    if (target.empty() || repl.empty()) return kErrInvalidParam;
    if (!known_repl_file) {
        bool is_dir = false;
        int rc = fs.stat(repl, &is_dir);
        if (rc < 0) return lookup_error(fs, repl, rc);
        if (is_dir) return kErrAccessDenied;
    }
    if (!known_target_file) {
        bool is_dir = false;
        int rc = fs.stat(target, &is_dir);
        if (rc < 0) return lookup_error(fs, target, rc);
        if (is_dir) return kErrAccessDenied;
    }
    if (equal_ci(target, repl)) return kErrSharingViolation;

    std::string aside;
    if (!backup.empty()) {
        if (equal_ci(backup, target) || equal_ci(backup, repl)) return kErrUnableToRemoveReplaced;
        // Remove any prior backup directly (ENOENT is fine; a directory or locked file fails).
        int rrc = fs.remove(backup);
        if (rrc < 0 && sce_errno(rrc) != kSceEnoent) return kErrUnableToRemoveReplaced;
        int mrc = fs.rename(target, backup);
        if (mrc < 0) {
            if (known_target_file && sce_errno(mrc) == kSceEnoent) return lookup_error(fs, target, mrc);
            return kErrUnableToRemoveReplaced;
        }
        aside = backup;
    } else {
        int arc = rename_aside(fs, target, aside);
        if (arc < 0) {
            if (known_target_file && sce_errno(arc) == kSceEnoent) return lookup_error(fs, target, arc);
            return kErrUnableToRemoveReplaced;
        }
        if (aside_used) *aside_used = aside;
    }
    int rrc = fs.rename(repl, target);
    if (rrc < 0) {
        if (fs.rename(aside, target) >= 0) {
            if (known_repl_file && sce_errno(rrc) == kSceEnoent) return lookup_error(fs, repl, rrc);
            return kErrUnableToMoveReplacement;
        }
        if (backup.empty() && aside_left) *aside_left = true;
        return kErrUnableToMoveReplacement2;
    }
    if (backup.empty() && fs.remove(aside) < 0 && aside_left) *aside_left = true;
    return kErrSuccess;
}

// --- Path canonicalisation for caches & clean-directory tracking ----------------------------
//
// Canonicalises Vita paths case-insensitively with forward slashes, collapsed repeated slashes,
// stripped trailing slashes, and an explicit slash after device prefixes so "ux0:data/x" and
// "ux0:/data/x" map to the exact same key ("ux0:/data/x", and "ux0:" -> "ux0:/").

inline std::string normalize_path_key(const std::string& path) {
    std::string k;
    k.reserve(path.size() + 1);
    for (unsigned char c : path) {
        char ch = (c == '\\') ? '/' : static_cast<char>(ascii_lower(c));
        // Collapse repeated slashes (e.g. "ux0:/a//b" -> "ux0:/a/b").
        if (ch == '/' && !k.empty() && k.back() == '/') continue;
        k.push_back(ch);
    }
    const size_t colon = k.find(':');
    const size_t first_slash = k.find('/');
    if (colon != std::string::npos && colon > 0 && (first_slash == std::string::npos || colon < first_slash)) {
        if (colon + 1 == k.size() || k[colon + 1] != '/') {
            k.insert(colon + 1, 1, '/');
        }
    }
    while (k.size() > 1 && k.back() == '/' && k[k.size() - 2] != ':') k.pop_back();
    return k;
}

inline std::string normalize_dir_key(const std::string& dir) { return normalize_path_key(dir); }

// --- Clean-directory tracker for `.radical-replace*` recovery -------------------------------
//
// Avoids repeated directory scans (sceIoDopen + sceIoDread) on ENOENT lookups and DeleteFileW
// once a directory has been verified free of `.radical-replace*` leftovers (by startup sweep,
// directory enumeration, CreateDirectoryW, or a prior ENOENT scan).

inline bool has_replace_aside(const std::vector<DirEntry>& entries) {
    std::string dummy;
    for (const DirEntry& de : entries) {
        if (!de.is_dir && parse_replace_aside(de.name, dummy)) return true;
    }
    return false;
}

class CleanReplaceDirTracker {
public:
    bool is_clean(const std::string& dir) const {
        if (dir.empty()) return false;
        return clean_.count(normalize_dir_key(dir)) != 0;
    }
    void mark_clean(const std::string& dir) {
        if (dir.empty()) return;
        clean_.insert(normalize_dir_key(dir));
    }
    void invalidate(const std::string& dir) {
        if (dir.empty()) return;
        clean_.erase(normalize_dir_key(dir));
    }
    void clear() { clean_.clear(); }
    size_t size() const { return clean_.size(); }

private:
    std::unordered_set<std::string> clean_;
};

// --- Coherent path-kind and stat cache ------------------------------------------------------
//
// Caches path existence/kind (Missing/File/Dir/Other) and optional full stat metadata (size +
// FILETIMEs) to eliminate redundant sceIoGetstat calls across File.Exists, Directory.Exists,
// GetFileAttributesExW, ReplaceFileW, MoveFileExW, DeleteFileW, and CreateDirectoryW.
//
// Generation counter makes lock-free syscall probing race-free: every mutation invalidates the
// path and increments `generation_` BEFORE the syscall, and on completion always invalidates
// the path (only filling the cache when `generation_` still matches, advancing `generation_`
// so concurrent probes that ran mid-mutation cannot poison the cache with transient ENOENT).

enum class CachedPathKind : uint8_t {
    Missing = 0,  // matches DN2CPP_PAL_PATH_MISSING
    File = 1,     // matches DN2CPP_PAL_PATH_FILE
    Dir = 2,      // matches DN2CPP_PAL_PATH_DIR
    Other = 3,    // matches DN2CPP_PAL_PATH_OTHER
};

struct CachedStat {
    CachedPathKind kind = CachedPathKind::Missing;
    int64_t size = 0;
    int64_t creation_time = 0;  // FILETIME
    int64_t access_time = 0;
    int64_t write_time = 0;
    bool has_attrs = false;     // true when size + FILETIMEs are populated (or kind == Missing)
};

class StatCache {
public:
    static constexpr size_t kDefaultMaxEntries = 512;
    static constexpr size_t kMaxDirSeedEntries = 128;

    // A zero capacity disables both stat entries and complete-directory snapshots.
    explicit StatCache(size_t max_entries = kDefaultMaxEntries) : max_entries_(max_entries) {}

    uint64_t generation() const { return generation_; }
    size_t size() const { return entries_.size(); }

    bool get(const std::string& path, CachedStat& out) const {
        if (path.empty()) return false;
        const std::string key = normalize_path_key(path);
        auto it = entries_.find(key);
        if (it != entries_.end()) {
            out = it->second;
            return true;
        }
        const std::string parent = parent_dir(path);
        if (!parent.empty() && complete_dirs_.count(normalize_dir_key(parent)) != 0) {
            out = CachedStat{};
            out.kind = CachedPathKind::Missing;
            out.has_attrs = true;
            return true;
        }
        return false;
    }

    bool is_known_file(const std::string& path) const {
        CachedStat st;
        return get(path, st) && st.kind == CachedPathKind::File;
    }

    bool is_known_dir(const std::string& path) const {
        CachedStat st;
        return get(path, st) && st.kind == CachedPathKind::Dir;
    }

    // Stores a read-only probe result if no mutation happened since `expected_gen`.
    bool put_stat_if_unchanged(uint64_t expected_gen, const std::string& path, const CachedStat& st) {
        if (!max_entries_ || path.empty() || expected_gen != generation_) return false;
        insert_bounded(normalize_path_key(path), st);
        return true;
    }

    // Seeds `dir` and all its listed children from a single directory enumeration if `expected_gen` still matches.
    // When `mark_complete` is true and the listing fits within `kMaxDirSeedEntries` and `max_entries_`, `dir` is
    // recorded in `complete_dirs_` so negative lookups of absent direct children resolve in O(1) without syscalls.
    bool seed_dir_listing(uint64_t expected_gen, const std::string& dir, const std::vector<DirEntry>& entries,
                          bool mark_complete = true) {
        if (!max_entries_ || dir.empty() || expected_gen != generation_) return false;
        const std::string dir_key = normalize_dir_key(dir);
        const size_t needed = entries.size() + 1;
        if (entries.size() > kMaxDirSeedEntries || needed > max_entries_) {
            // Too large to cache whole: still mark `dir` itself as a known directory (preserving attrs if present).
            if (auto it = entries_.find(dir_key); it == entries_.end() || it->second.kind != CachedPathKind::Dir) {
                CachedStat d;
                d.kind = CachedPathKind::Dir;
                d.has_attrs = false;
                insert_bounded(dir_key, d);
            }
            return false;
        }
        if (entries_.size() + needed > max_entries_) {
            entries_.clear();
            complete_dirs_.clear();
        }
        // Remove any stale direct-child entries under `dir` before inserting the fresh snapshot.
        const std::string prefix = (!dir_key.empty() && dir_key.back() == '/') ? dir_key : (dir_key + "/");
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->first.size() > prefix.size() && it->first.compare(0, prefix.size(), prefix) == 0 &&
                it->first.find('/', prefix.size()) == std::string::npos) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        if (auto it = entries_.find(dir_key); it == entries_.end() || it->second.kind != CachedPathKind::Dir) {
            CachedStat d;
            d.kind = CachedPathKind::Dir;
            d.has_attrs = false;
            entries_[dir_key] = d;
        }
        for (const DirEntry& de : entries) {
            if (de.name.empty()) continue;
            CachedStat cs;
            cs.kind = de.is_dir ? CachedPathKind::Dir : CachedPathKind::File;
            cs.size = (!de.is_dir && de.size > 0) ? de.size : 0;
            cs.creation_time = de.creation_time;
            cs.access_time = de.access_time;
            cs.write_time = de.write_time;
            cs.has_attrs = true;
            entries_[normalize_path_key(join_dir_entry(dir, de.name))] = cs;
        }
        if (mark_complete) complete_dirs_.insert(dir_key);
        else complete_dirs_.erase(dir_key);
        return true;
    }

    // Invalidates `path` and returns the new generation token.
    uint64_t invalidate(const std::string& path) {
        ++generation_;
        if (!path.empty()) {
            const std::string key = normalize_path_key(path);
            entries_.erase(key);
            complete_dirs_.erase(key);
            const std::string parent = parent_dir(path);
            if (!parent.empty()) complete_dirs_.erase(normalize_dir_key(parent));
        }
        return generation_;
    }

    // Invalidates `dir` and all cached descendants under `dir/`.
    uint64_t invalidate_tree(const std::string& dir) {
        ++generation_;
        if (dir.empty()) return generation_;
        const std::string key = normalize_path_key(dir);
        const std::string prefix = (!key.empty() && key.back() == '/') ? key : (key + "/");
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->first == key ||
                (it->first.size() > prefix.size() && it->first.compare(0, prefix.size(), prefix) == 0)) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        const std::string parent = parent_dir(dir);
        if (!parent.empty()) complete_dirs_.erase(normalize_dir_key(parent));
        for (auto it = complete_dirs_.begin(); it != complete_dirs_.end();) {
            if (*it == key || (it->size() > prefix.size() && it->compare(0, prefix.size(), prefix) == 0)) {
                it = complete_dirs_.erase(it);
            } else {
                ++it;
            }
        }
        return generation_;
    }

    // Finishes a successful mutation: always invalidates `path` and advances `generation_`,
    // only populating `kind` when `expected_gen` still matches (never leaving a stale entry
    // on token mismatch).
    bool commit_kind(uint64_t expected_gen, const std::string& path, CachedPathKind kind) {
        if (!max_entries_ || path.empty()) return false;
        const bool match = (expected_gen == generation_);
        ++generation_;
        std::string key = normalize_path_key(path);
        complete_dirs_.erase(key);
        const std::string parent = parent_dir(path);
        if (!parent.empty()) complete_dirs_.erase(normalize_dir_key(parent));
        if (!match) {
            entries_.erase(key);
            return false;
        }
        CachedStat st;
        st.kind = kind;
        st.has_attrs = (kind == CachedPathKind::Missing);
        insert_bounded(std::move(key), st);
        return true;
    }

    uint64_t clear() {
        ++generation_;
        entries_.clear();
        complete_dirs_.clear();
        return generation_;
    }

private:
    void insert_bounded(std::string key, const CachedStat& st) {
        auto it = entries_.find(key);
        if (it != entries_.end()) {
            it->second = st;
            return;
        }
        if (entries_.size() >= max_entries_) {
            entries_.clear();
            complete_dirs_.clear();
        }
        entries_.emplace(std::move(key), st);
    }

    size_t max_entries_;
    uint64_t generation_ = 1;
    std::unordered_map<std::string, CachedStat> entries_;
    std::unordered_set<std::string> complete_dirs_;
};

// --- Directory listings -------------------------------------------------------------------------
//
// A listing is the folder's whole content only when the stream reached its end: a read error midway leaves a partial
// listing, which must not be cached as complete (a missing name would then read as "no such file": a save slot as empty).

enum class DirListResult {
    Ok,          // reached the end: `out` is every entry
    TooMany,     // stopped at `max_entries`; `out` is cleared
    ReadFailed,  // a read failed midway: `out` holds the entries read before it, not the folder's whole content
};

// Drains a directory stream. `next(DirEntry&)` returns > 0 for an entry, 0 at the end, < 0 for an error (stored in
// `*err`). "." and ".." are skipped. `max_entries` 0: no limit.
template <class Next>
DirListResult drain_dir_entries(Next&& next, std::vector<DirEntry>& out, size_t max_entries = 0, int* err = nullptr) {
    out.clear();
    while (true) {
        DirEntry de;
        const int r = next(de);
        if (r == 0) return DirListResult::Ok;
        if (r < 0) {
            if (err) *err = r;
            return DirListResult::ReadFailed;
        }
        if (de.name == "." || de.name == "..") continue;
        if (max_entries > 0 && out.size() >= max_entries) {
            out.clear();
            return DirListResult::TooMany;
        }
        out.push_back(std::move(de));
    }
}

// Caches a listing in `cache` (and, when `clean_dirs` is given and no `.radical-replace*` file is listed, marks the folder
// clean) only when it is the folder's whole content. Returns whether it seeded the cache.
inline bool seed_from_listing(StatCache& cache, uint64_t expected_gen, const std::string& dir,
                              const std::vector<DirEntry>& entries, DirListResult result,
                              CleanReplaceDirTracker* clean_dirs = nullptr) {
    if (result != DirListResult::Ok) return false;
    const bool clean = !has_replace_aside(entries);
    if (clean && clean_dirs) clean_dirs->mark_clean(dir);
    return cache.seed_dir_listing(expected_gen, dir, entries, clean);
}

// Formats an (argc, argv) vector into a Windows CommandLineToArgvW-compatible command line string
// so CoreLib's Environment.GetCommandLineArgs() recovers each argument verbatim on targets without
// a native OS command line (PS Vita).
inline std::string format_windows_command_line(int argc, const char* const argv[]) {
    std::string joined;
    for (int i = 0; i < argc; ++i) {
        if (i > 0) joined.push_back(' ');
        const char* s = (argv && argv[i]) ? argv[i] : "";
        const bool need_quotes = (*s == '\0') || (std::strpbrk(s, " \t\n\v\"") != nullptr);
        if (!need_quotes) {
            joined.append(s);
            continue;
        }
        joined.push_back('"');
        size_t backslashes = 0;
        for (const char* p = s; *p; ++p) {
            if (*p == '\\') {
                ++backslashes;
            } else if (*p == '"') {
                joined.append(backslashes * 2 + 1, '\\');
                joined.push_back('"');
                backslashes = 0;
            } else {
                if (backslashes) {
                    joined.append(backslashes, '\\');
                    backslashes = 0;
                }
                joined.push_back(*p);
            }
        }
        if (backslashes) joined.append(backslashes * 2, '\\');
        joined.push_back('"');
    }
    return joined;
}

}  // namespace radical::win32shim
