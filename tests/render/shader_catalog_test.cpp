// Run once per synthetic pack by tools/tests/test_shader_catalog.py (assets::open is process-wide).
#include <filesystem>
#include <string>

#include "assets/assets.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/shader_catalog.h"
#include "serialize/asset_db.h"
#include "serialize/pooled_fs.h"
#include "test_assert.h"

using namespace radical;
using namespace radical::render;
using test::check;

static int catalog_reads = 0;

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
    serialize::set_read_observer([](const std::string& path, uint64_t, size_t, uint64_t) {
        if (serialize::base_name(path) == "radical-shaders.bin") ++catalog_reads;
    });
    if (mode == "fallback" || mode == "disabled") {
        check(!find_shader("Absent") && db.files().size() > initial, "untrusted catalog discovers shared files");
        if (mode == "disabled") check(catalog_reads == 0, "disabled catalog is never read");
        source("Late", "sharedassets0.assets");
    } else if (mode == "changed") {
        source("Edit", "sharedassets0.assets");
    } else if (mode == "extra") {
        // The extra file fails validation after the catalog has been fully parsed.
        ShaderCatalog rejected;
        check(!rejected.excludes(db, "Absent") && !rejected.excludes(db, "Absent") && catalog_reads == 1,
              "failed catalog stays rejected without retrying");
        source("Absent", "sharedassets2.assets");
    } else {
        check(!find_shader("Absent"), "missing shader");
        check(db.files().size() == initial, "proven miss opens no additional files");
        check(!find_shader("Another") && !find_shader("Absent"), "repeated misses");
        check(catalog_reads == 1 && db.files().size() == initial, "one catalog read and no shared discovery");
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
    serialize::set_read_observer(nullptr);
    return test::summary("shader_catalog");
}
