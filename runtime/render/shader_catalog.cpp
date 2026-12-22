// Optional radical-shaders.bin (tools/shader_catalog.py). Validate the stationary pack once,
// without opening any serialized file that Shader.Find has not already searched.
#include "render/shader_catalog.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __vita__
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>
#else
#include <filesystem>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>
#endif
#endif

#include "core/log.h"
#include "serialize/asset_db.h"
#include "serialize/value.h"

namespace radical::render {
namespace {

using namespace serialize;

bool reject(const char* reason, const std::string& path = {}) {
    RWARN_ONCE("shader", "shader catalog ignored: %s%s%s", reason, path.empty() ? "" : ": ", path.c_str());
    return false;
}

// A new sharedassets file may be a BuildSettings root even before any PPtr opens it.
// Consume the expected root files as we see them, so an incomplete listing also fails.
bool check_root(const std::string& dir, std::unordered_map<std::string, uint64_t>& pending) {
    auto entry = [&](const std::string& name, uint64_t size) {
        const std::string key = to_lower(name);
        auto it = pending.find(key);
        if (it == pending.end()) {
            if (key.size() >= 7 && key.compare(key.size() - 7, 7, ".assets") == 0)
                return reject("unlisted asset file", name);
            return true;
        }
        if (size != it->second) return reject("file size changed", name);
        pending.erase(it);
        return true;
    };
#ifdef __vita__
    const int fd = sceIoDopen(dir.c_str());
    if (fd < 0) return reject("cannot open data directory", dir);
    SceIoDirent item;
    int rc;
    for (;;) {
        std::memset(&item, 0, sizeof(item));
        rc = sceIoDread(fd, &item);
        if (rc <= 0) break;
        const SceIoStat& st = item.d_stat;
        if (!SCE_S_ISREG(st.st_mode)) continue;
        if (st.st_size < 0) {
            sceIoDclose(fd);
            return reject("invalid file size", item.d_name);
        }
        if (!entry(item.d_name, uint64_t(st.st_size))) {
            sceIoDclose(fd);
            return false;
        }
    }
    sceIoDclose(fd);
    if (rc < 0) return reject("cannot read data directory", dir);
#else
    namespace fs = std::filesystem;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) {
            if (ec) break;
            continue;
        }
        const auto size = it->file_size(ec);
        if (ec) break;
        if (!entry(it->path().filename().u8string(), size)) return false;
    }
    if (ec) return reject("cannot read data directory", dir);
#endif
    return pending.empty() || reject("missing file", pending.begin()->first);
}

bool check_nested(const std::string& path, uint64_t expected) {
#ifdef __vita__
    SceIoStat st{};
    return sceIoGetstat(path.c_str(), &st) >= 0 && SCE_S_ISREG(st.st_mode) &&
           st.st_size >= 0 && uint64_t(st.st_size) == expected;
#else
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto p = fs::u8path(path);
    return fs::is_regular_file(p, ec) && fs::file_size(p, ec) == expected && !ec;
#endif
}

// globalgamemanagers is open before any lookup. Check its contents through the existing
// handle, in bounded chunks even for large games. Copying a pack can change all its timestamps.
bool check_build(SerializedFile* ggm, uint64_t size, uint32_t expected) {
    if (!ggm || ggm->file_size() != size) return false;
    std::vector<uint8_t> chunk(64 * 1024);
    uint32_t crc = 0;
    for (uint64_t pos = 0; pos < size;) {
        const size_t n = std::min<uint64_t>(size - pos, chunk.size());
        if (!ggm->read_range(pos, chunk.data(), n)) return false;
        crc = crc32(chunk.data(), n, crc);
        pos += n;
    }
    return crc == expected;
}

}  // namespace

ShaderCatalog::~ShaderCatalog() {
#ifdef _WIN32
    if (changes_ && changes_ != INVALID_HANDLE_VALUE) FindCloseChangeNotification(changes_);
#elif defined(__linux__)
    if (changes_ >= 0) close(changes_);
#endif
}

bool ShaderCatalog::load(serialize::AssetDatabase& db) {
    const char* path = std::getenv("RADICAL_SHADER_CATALOG");
    if (path && (!std::strcmp(path, "0") || !std::strcmp(path, "none"))) return false;
    auto file = db.file_system().open(path && *path ? path : join_path(db.data_dir(), "radical-shaders.bin"));
    if (!file) {
        if (path && *path) return reject("cannot open configured catalog", path);
        return false;  // Most packs don't ship a catalog.
    }
    if (!db.overlay_dir().empty()) return reject("data overlay active");
    if (&db.file_system() != &default_file_system()) return reject("non-native filesystem");
    if (file->size() < 20 || file->size() > 1024 * 1024) return reject("invalid catalog size");
    std::vector<uint8_t> bytes(file->size());
    if (!file->read(0, bytes.data(), bytes.size())) return reject("catalog read failed");
    const size_t payload = bytes.size() - 4;
    ByteReader r(bytes.data(), payload);
    if (r.u32() != 0x32435352) return reject("expected RSC2");
    if (crc32(bytes.data(), payload) != ByteReader(bytes.data() + payload, 4).u32())
        return reject("catalog CRC mismatch");
    const uint32_t file_count = r.u32(), name_count = r.u32(), build_crc = r.u32();
    std::unordered_map<std::string, uint64_t> roots;
    std::string key;
    for (uint32_t i = 0; i < file_count; ++i) {
        if (!r.cstr(key) || key.empty() || key.front() == '/' || key.find_first_of("\\:") != std::string::npos ||
            key.find("..") != std::string::npos) return reject("invalid file path");
        const uint64_t size = r.u64();
        const std::string lower = to_lower(key);
        if (!r.ok() || !files_.insert(lower).second) return reject("invalid file record", key);
        if (key.find('/') == std::string::npos) roots.emplace(lower, size);
        else if (!check_nested(join_path(db.data_dir(), key), size)) return reject("missing or resized file", key);
    }
    for (uint32_t i = 0; i < name_count; ++i) {
        if (!r.cstr(key) || key.empty() || (!names_.empty() && key <= names_.back()))
            return reject("invalid shader name list");
        names_.push_back(key);
    }
    if (r.remaining()) return reject("trailing data");
    auto ggm = roots.find("globalgamemanagers");
    if (ggm == roots.end() || !check_build(db.file("globalgamemanagers"), ggm->second, build_crc))
        return reject("globalgamemanagers build mismatch");
    // On PC a sharedassets file can appear between lookups. Subscribe before taking the
    // directory snapshot so later misses need no directory walks, stats or timestamp checks.
#ifdef _WIN32
    changes_ = FindFirstChangeNotificationW(std::filesystem::u8path(db.data_dir()).c_str(), FALSE,
                                            FILE_NOTIFY_CHANGE_FILE_NAME);
    if (changes_ == INVALID_HANDLE_VALUE) return reject("cannot monitor data directory");
#elif defined(__linux__)
    changes_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (changes_ < 0 || inotify_add_watch(changes_, db.data_dir().c_str(), IN_CREATE | IN_MOVED_TO | IN_MOVE_SELF |
                                         IN_DELETE | IN_DELETE_SELF | IN_MOVED_FROM) < 0)
        return reject("cannot monitor data directory");
#endif
    return check_root(db.data_dir(), roots);
}

bool ShaderCatalog::excludes(serialize::AssetDatabase& db, const std::string& name) {
    const bool first = state_ == State::Unloaded;
    if (first) state_ = load(db) ? State::Ready : State::Rejected;
    if (state_ != State::Ready) return false;
    // discover_shared follows externals from *all* open files, including scenes and later additions.
    for (const SerializedFile* f : db.files())
        if (!files_.count(to_lower(f->name()))) return reject("uncovered open file", f->name());
#ifdef _WIN32
    if (WaitForSingleObject(changes_, 0) != WAIT_TIMEOUT) return reject("data directory changed during play");
#elif defined(__linux__)
    pollfd event{changes_, POLLIN, 0};
    if (poll(&event, 1, 0) != 0) return reject("data directory changed during play");
#endif
    if (first) RLOG("shader", "accepted shader catalog: %zu names in %zu files", names_.size(), files_.size());
    return !std::binary_search(names_.begin(), names_.end(), name);
}

}  // namespace radical::render
