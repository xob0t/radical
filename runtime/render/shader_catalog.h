#pragma once

#include <string>

namespace radical::serialize { class AssetDatabase; }

namespace radical::render {

// A negative hint only. Check live objects and the open-file index first.
bool shader_catalog_excludes(serialize::AssetDatabase& db, const std::string& name);

}  // namespace radical::render
