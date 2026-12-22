#pragma once

#include <string>
#include <unordered_set>
#include <vector>

namespace radical::serialize { class AssetDatabase; }

namespace radical::render {

// Owned by the current database's ShaderFileIndex. Check live objects and open files first.
class ShaderCatalog {
public:
    ShaderCatalog() = default;
    ~ShaderCatalog();
    ShaderCatalog(const ShaderCatalog&) = delete;
    ShaderCatalog& operator=(const ShaderCatalog&) = delete;
    bool excludes(serialize::AssetDatabase& db, const std::string& name);

private:
    bool load(serialize::AssetDatabase& db);
    enum class State { Unloaded, Ready, Rejected };
    State state_ = State::Unloaded;
    std::unordered_set<std::string> files_;
    std::vector<std::string> names_;
#if defined(_WIN32)
    void* changes_ = nullptr;
#elif defined(__linux__)
    int changes_ = -1;
#endif
};

}  // namespace radical::render
