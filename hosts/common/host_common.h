// Shared desktop host logic (Windows and Linux): CLI parsing, manifest verification, environment
// path absolutization, --export-cg-jobs, sandbox/player setup, and il2cpp/player lifecycle.
// Each platform host (hosts/pc/main.cpp, hosts/linux/main.cpp) supplies only its OS layer via Platform.
#pragma once

#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "core/mutex.h"
#include "gfx/gxm/shader_cache.h"
#include "scripting/il2cpp_api.h"

namespace radical::render {
struct ShaderData;
}

namespace radical::host {

// Platform hooks supplied by hosts/pc/main.cpp (Windows) and hosts/linux/main.cpp (Linux).
// All paths passed into and returned by these hooks are UTF-8 (Windows converts to/from UTF-16 at the OS boundary).
struct Platform {
    char path_sep = '/';
    const char* default_game_assembly = "GameAssembly.so";  // "GameAssembly.dll" on Windows

    // Resolves `in` against the current directory without requiring the target to exist.
    // On failure returns false and writes an OS-specific reason to `err` (may be empty).
    bool (*full_path)(const std::string& in, std::string& out, std::string& err) = nullptr;
    bool (*exists)(const std::string& path) = nullptr;
    bool (*is_dir)(const std::string& path) = nullptr;
    void (*make_dirs)(const std::string& path) = nullptr;
    bool (*chdir_to)(const std::string& path, std::string& err) = nullptr;

    std::FILE* (*fopen_rb)(const std::string& path) = nullptr;
    std::FILE* (*fopen_wb)(const std::string& path) = nullptr;
    // Removes a file; returns true if removed or already absent. On failure writes `err`.
    bool (*remove_file_if_exists)(const std::string& path, std::string& err) = nullptr;

    // Lowercase hex SHA-256 of `path`, or empty on read failure.
    std::string (*sha256_file)(const std::string& path) = nullptr;

    std::string (*exe_dir)() = nullptr;

    // Environment variables (UTF-8).
    bool (*get_env)(const char* name, std::string& out) = nullptr;
    bool (*set_env)(const char* name, const std::string& value, std::string& err) = nullptr;

    // Finds `<game_dir>/<name>_Data` and sets `data_dir` and `exe_path`. Returns false if none found.
    bool (*find_data_dir)(const std::string& game_dir, std::string& data_dir, std::string& exe_path) = nullptr;
    // Lists plugin filenames in `dir` (*.dll on Windows, *.so on Linux).
    std::vector<std::string> (*list_plugins)(const std::string& dir) = nullptr;

    // Normalizes a native path to Unity's forward-slash convention (no-op on POSIX).
    std::string (*to_unity_path)(std::string path) = nullptr;

    void (*install_crash_handlers)() = nullptr;
    void (*set_plugins_dir)(const std::string& dir) = nullptr;
    Il2CppSetFindPlugInCallback find_plugin_callback = nullptr;

    // Loads GameAssembly, registers its module range with icalls::set_game_module, initializes
    // player::timing, applies any platform deterministic hooks, and loads il2cpp exports.
    bool (*load_game_assembly)(const std::string& ga_path) = nullptr;

    // Flushes stdout and terminates the process immediately without running destructors/atexit.
    [[noreturn]] void (*fast_exit)(int rc) = nullptr;
};

// Thread-safe stable string interning for P/Invoke plugin paths returned to libil2cpp
// (which retains the raw pointer for the lifetime of the process).
template <class String>
class PluginPathCache {
public:
    const typename String::value_type* intern(const String& path) {
        std::lock_guard<platform::Mutex> lock(mutex_);
        for (const String& existing : paths_) {
            if (existing == path) return existing.c_str();
        }
        paths_.push_back(path);
        return paths_.back().c_str();
    }

private:
    platform::Mutex mutex_;
    std::deque<String> paths_;
};

// Portable software SHA-256 of a file using `os.fopen_rb` (lowercase hex, or empty on failure).
std::string sha256_file_software(const std::string& path, const Platform& os);

// Appends all Vita Cg -> GXP compile jobs for a single ShaderData (expanding lazy variant tables on demand).
// Sets `any_legacy_prepass` if any matched pass uses PrePassBase/PrePassFinal. Returns true if any job was emitted.
bool collect_shader_cg_jobs(const render::ShaderData& sd, std::map<uint64_t, gfx::gxm::CgCompileJob>& jobs,
                            bool& any_legacy_prepass);

// Runs the shared desktop host flow (args should exclude argv[0]).
int run(const std::vector<std::string>& args, const Platform& os);

}  // namespace radical::host
