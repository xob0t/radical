// Run once per synthetic pack by tools/tests/test_shader_catalog.py (assets::open is process-wide).
#include <filesystem>
#include <string>

#include "assets/assets.h"
#include "render/material.h"
#include "render/objects.h"
#include "serialize/asset_db.h"
#include "test_assert.h"

using namespace radical;
using namespace radical::render;
using test::check;

int main(int argc, char** argv) {
    if (argc != 3 || !assets::open(argv[1], argv[1])) return 2;
    auto& db = assets::db();
    const std::string mode = argv[2];
    auto source = [](const char* name, const char* file) {
        Shader* s = find_shader(name);
        check(s && s->name == name && s->data && s->data->source.file &&
              s->data->source.file->name() == file, "%s from %s", name, file);
    };
    source("Common", "resources.assets");
    source("Default", "Resources/unity default resources");
    source("Extra", "Resources/unity_builtin_extra");
    const size_t initial = db.files().size();
    check(initial == 5, "only common files opened");
    if (mode == "fallback") {
        check(!find_shader("Absent") && db.files().size() > initial, "untrusted catalog discovers shared files");
        source("Late", "sharedassets0.assets");
    } else if (mode == "changed") {
        source("Edit", "sharedassets0.assets");
    } else {
        check(!find_shader("Absent"), "missing shader");
        check(db.files().size() == initial, "proven miss opens no additional files");
        if (mode == "added") {
            const std::filesystem::path dir(argv[1]);
            std::filesystem::rename(dir / "new", dir / "sharedassets2.assets");
            source("Absent", "sharedassets2.assets");
        } else if (mode == "dynamic") {
            check(db.file("bundle-member") != nullptr, "new file opened");
            source("Dynamic", "bundle-member");
            source("Absent", "bundle-dependency");
        } else {
            {
                Shader live;
                live.name = "Late";
                check(find_shader("Late") == &live && db.files().size() == initial, "live shader wins");
            }
            source("Late", "sharedassets0.assets");
            check(db.files().size() > initial, "late hit after miss discovers shared files");
            source("Duplicate", "sharedassets0.assets");
            source("External", "other");
        }
    }
    return test::summary("shader_catalog");
}
