// Optional radical-shaders.bin (tools/shader_catalog.py). Validate on the rare miss only.
// Never open a serialized file to check a catalog, or assume a previous miss is still valid.
#include "render/shader_catalog.h"

#include <cstdlib>
#include <unordered_map>

#ifdef __vita__
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>
#else
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif
#endif

#include "serialize/asset_db.h"

namespace radical::render {
namespace {

using namespace serialize;

struct Stamp {
    uint64_t size, modified, extra;
};
using Files = std::unordered_map<std::string, Stamp>;

#ifdef __vita__
bool matches(const SceIoStat& st, Stamp expected) {
    const auto& t = st.st_mtime;
    uint64_t date = (uint64_t(t.year) * 100 + t.month) * 100 + t.day;
    uint64_t time = (t.hour * 100 + t.minute) * 100 + t.second;
    return SCE_S_ISREG(st.st_mode) && uint64_t(st.st_size) == expected.size &&
           date * 1000000 + time == expected.modified && t.microsecond == expected.extra;
}
#endif

bool matches(const std::string& path, Stamp expected) {
#ifdef __vita__
    SceIoStat st{};
    return sceIoGetstat(path.c_str(), &st) >= 0 && matches(st, expected);
#elif defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA st{};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &st) ||
        (st.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return false;
    auto ns = [](FILETIME t) {
        return (((uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime) - 116444736000000000ull) * 100;
    };
    return ((uint64_t(st.nFileSizeHigh) << 32) | st.nFileSizeLow) == expected.size &&
           ns(st.ftLastWriteTime) == expected.modified && ns(st.ftCreationTime) == expected.extra;
#else
    struct stat st{};
    if (stat(path.c_str(), &st) || !S_ISREG(st.st_mode)) return false;
    auto ns = [](timespec t) { return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec; };
    return uint64_t(st.st_size) == expected.size && ns(st.st_mtim) == expected.modified &&
           ns(st.st_ctim) == expected.extra;
#endif
}

// A new sharedassets file may be a BuildSettings root even before any PPtr opens it.
bool covers_data(const std::string& dir, Files& pending) {
    auto asset = [](const std::string& name) {
        return name.size() >= 7 && to_lower(name.substr(name.size() - 7)) == ".assets";
    };
#ifdef __vita__
    // d_stat already covers most of the pack. Only nested resources need separate lookups.
    const int fd = sceIoDopen(dir.c_str());
    if (fd < 0) return false;
    SceIoDirent entry{};
    int rc;
    while ((rc = sceIoDread(fd, &entry)) > 0) {
        auto it = pending.find(entry.d_name);
        if (it != pending.end()) {
            if (!matches(entry.d_stat, it->second)) break;
            pending.erase(it);
        } else if (asset(entry.d_name)) break;
    }
    sceIoDclose(fd);
    if (rc != 0) return false;
#else
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().u8string();
        if (asset(name) && !pending.count(name)) return false;
    }
    if (ec) return false;
#endif
    for (const auto& [key, stamp] : pending)
        if (!matches(join_path(dir, key), stamp)) return false;
    return true;
}

}  // namespace

bool shader_catalog_excludes(serialize::AssetDatabase& db, const std::string& name) {
    // Metadata below is for native files only. A mounted or overlaid file may have the same relative name.
    if (!db.overlay_dir().empty() || &db.file_system() != &serialize::default_file_system()) return false;
    const char* override_path = std::getenv("RADICAL_SHADER_CATALOG");
    auto file = db.file_system().open(override_path && *override_path ? override_path :
                                      join_path(db.data_dir(), "radical-shaders.bin"));
    if (!file || file->size() < 16 || file->size() > 1024 * 1024) return false;
    std::vector<uint8_t> bytes(file->size());
    if (!file->read(0, bytes.data(), bytes.size())) return false;
    const size_t payload = bytes.size() - 4;
    ByteReader r(bytes.data(), payload);
    if (r.u32() != 0x31435352 || crc32(bytes.data(), payload) != ByteReader(bytes.data() + payload, 4).u32())
        return false;  // RSC1
    const uint32_t file_count = r.u32(), name_count = r.u32();
    Files files;
    std::string key;
    for (uint32_t i = 0; i < file_count; ++i) {
        if (!r.cstr(key) || key.empty() || key.front() == '/' || key.find_first_of("\\:") != std::string::npos ||
            key.find("..") != std::string::npos) return false;
        const Stamp stamp{r.u64(), r.u64(), r.u64()};
        if (!r.ok() || !files.emplace(key, stamp).second) return false;
    }
    std::string previous;
    for (uint32_t i = 0; i < name_count; ++i) {
        if (!r.cstr(key) || key <= previous || key == name) return false;
        previous.swap(key);
    }
    if (r.remaining() || !files.count("globalgamemanagers")) return false;
    // discover_shared follows externals from *all* open files, including scenes and later additions.
    for (const SerializedFile* f : db.files())
        if (!files.count(f->name())) return false;
    return covers_data(db.data_dir(), files);
}

}  // namespace radical::render
