// Unit tests for runtime/assets/settings.cpp:
// - PlayerSettings partial/EOF resilience on Unity 6000.3 with <data_dir>/app.info fallback
// - TagManager m_SortingLayers parsing (name, uniqueID, 0-based order) and sorting_layer_order()
// - GraphicsSettings: the desktop tier's (Tier3) HDR mode and useHDR
//
// Also accepts optional `--smoke <data_dir> <schema_dir>` to inspect a real Unity game's settings.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/settings.h"
#include "core/log.h"
#include "serialize/asset_db.h"
#include "serialize/io.h"
#include "serialize/schema.h"

using namespace radical::assets;
using namespace radical::serialize;

namespace radical::assets {
// Lightweight stubs so this test links settings.cpp without the full player/render/audio runtime.
bool is_open() { return false; }
AssetDatabase& db() { std::abort(); }
}  // namespace radical::assets

namespace {

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what);
    }
}

class MapFileSystem : public IFileSystem {
public:
    void add(const std::string& path, std::vector<uint8_t> bytes) { files_[path] = std::move(bytes); }
    void add_text(const std::string& path, const std::string& text) {
        files_[path] = std::vector<uint8_t>(text.begin(), text.end());
    }
    std::unique_ptr<IFile> open(const std::string& path) override {
        auto it = files_.find(path);
        if (it == files_.end()) return nullptr;
        return std::make_unique<MemoryFile>(it->second);
    }

private:
    std::unordered_map<std::string, std::vector<uint8_t>> files_;
};

void push_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}

void push_le16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
}

void push_le32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 24));
}

void push_le64(std::vector<uint8_t>& v, uint64_t x) {
    push_le32(v, uint32_t(x));
    push_le32(v, uint32_t(x >> 32));
}

void push_rtts_str(std::vector<uint8_t>& v, const std::string& s) {
    push_le32(v, uint32_t(s.size()));
    v.insert(v.end(), s.begin(), s.end());
}

void push_unity_str(std::vector<uint8_t>& v, const std::string& s) {
    push_le32(v, uint32_t(s.size()));
    v.insert(v.end(), s.begin(), s.end());
    while (v.size() % 4) v.push_back(0);
}

struct NodeSpec {
    uint8_t level;
    const char* type;
    const char* name;
    int32_t byte_size;
    uint32_t meta_flag;
};

// Builds a minimal RTTS v1 schema for Unity 6000.3.23f1 with PlayerSettings (129), TagManager (78) and
// GraphicsSettings (30, its three tiers only).
std::vector<uint8_t> build_schema() {
    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> str_idx;
    auto sid = [&](const std::string& s) -> uint32_t {
        auto it = str_idx.find(s);
        if (it != str_idx.end()) return it->second;
        uint32_t id = uint32_t(strings.size());
        strings.push_back(s);
        str_idx[s] = id;
        return id;
    };
    sid("");

    const std::vector<NodeSpec> ps_nodes = {
        {0, "PlayerSettings", "Base", -1, 0},
        {1, "string", "companyName", -1, 0x8000},
        {2, "Array", "Array", -1, 0x4001},
        {3, "int", "size", 4, 1},
        {3, "char", "data", 1, 1},
        {1, "string", "productName", -1, 0x8000},
        {2, "Array", "Array", -1, 0x4001},
        {3, "int", "size", 4, 1},
        {3, "char", "data", 1, 1},
        {1, "int", "defaultScreenWidth", 4, 0},
        {1, "int", "defaultScreenHeight", 4, 0},
        {1, "int", "m_ActiveColorSpace", 4, 0},
        {1, "bool", "runInBackground", 1, 0x4000},
        {1, "string", "macAppStoreCategory", -1, 0x8000},
        {2, "Array", "Array", -1, 0x4001},
        {3, "int", "size", 4, 1},
        {3, "char", "data", 1, 1},
        {1, "int", "fullscreenMode", 4, 0},
    };

    const std::vector<NodeSpec> tm_nodes = {
        {0, "TagManager", "Base", -1, 0},
        {1, "vector", "tags", -1, 0x8000},
        {2, "Array", "Array", -1, 0xC000},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0x8000},
        {4, "Array", "Array", -1, 0x4001},
        {5, "int", "size", 4, 1},
        {5, "char", "data", 1, 1},
        {1, "vector", "layers", -1, 0x8000},
        {2, "Array", "Array", -1, 0xC000},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0x8000},
        {4, "Array", "Array", -1, 0x4001},
        {5, "int", "size", 4, 1},
        {5, "char", "data", 1, 1},
        {1, "vector", "m_SortingLayers", -1, 0x8000},
        {2, "Array", "Array", -1, 0xC000},
        {3, "int", "size", 4, 0},
        {3, "SortingLayerEntry", "data", -1, 0x8000},
        {4, "string", "name", -1, 0x8000},
        {5, "Array", "Array", -1, 0x4001},
        {6, "int", "size", 4, 1},
        {6, "char", "data", 1, 1},
        {4, "unsigned int", "uniqueID", 4, 0x4000},
    };

    std::vector<NodeSpec> gs_nodes = {{0, "GraphicsSettings", "Base", -1, 0}};
    for (const char* tier : {"m_TierSettings_Tier1", "m_TierSettings_Tier2", "m_TierSettings_Tier3"}) {
        const std::vector<NodeSpec> t = {
            {1, "TierGraphicsSettings", tier, -1, 0},
            {2, "int", "renderingPath", 4, 0},
            {2, "int", "hdrMode", 4, 0},
            {2, "int", "realtimeGICPUUsage", 4, 0},
            {2, "bool", "useCascadedShadowMaps", 1, 0},
            {2, "bool", "prefer32BitShadowMaps", 1, 0},
            {2, "bool", "enableLPPV", 1, 0},
            {2, "bool", "useHDR", 1, 0x4000},
        };
        gs_nodes.insert(gs_nodes.end(), t.begin(), t.end());
    }
    const std::vector<NodeSpec> gs_sort = {
        {1, "int", "m_TransparencySortMode", 4, 0},
        {1, "Vector3f", "m_TransparencySortAxis", 12, 0},
        {2, "float", "x", 4, 0},
        {2, "float", "y", 4, 0},
        {2, "float", "z", 4, 0},
    };
    gs_nodes.insert(gs_nodes.end(), gs_sort.begin(), gs_sort.end());

    std::vector<NodeSpec> bs_nodes = {
        {0, "BuildSettings", "Base", -1, 0},
        {1, "vector", "scenes", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0},
        {4, "Array", "Array", -1, 0x4000},
        {5, "int", "size", 4, 0},
        {5, "char", "data", 1, 0},
    };

    struct ClassDef {
        int32_t id;
        const char* name;
        const std::vector<NodeSpec>* nodes;
    };
    const ClassDef classes[] = {
        {30, "GraphicsSettings", &gs_nodes},
        {78, "TagManager", &tm_nodes},
        {129, "PlayerSettings", &ps_nodes},
        {141, "BuildSettings", &bs_nodes},
    };
    // Pre-intern all strings.
    for (const auto& c : classes) {
        sid(c.name);
        for (const auto& n : *c.nodes) {
            sid(n.type);
            sid(n.name);
        }
    }

    std::vector<uint8_t> out;
    out.insert(out.end(), {'R', 'T', 'T', 'S'});
    push_le32(out, 1);
    push_rtts_str(out, "6000.3.23f1");
    push_rtts_str(out, "synthetic test schema");
    push_le32(out, uint32_t(strings.size()));
    for (const std::string& s : strings) push_rtts_str(out, s);
    push_le32(out, 0);  // common strings
    push_le32(out, uint32_t(sizeof(classes) / sizeof(classes[0])));  // classes
    for (const auto& c : classes) {
        push_le32(out, uint32_t(c.id));
        push_le32(out, sid(c.name));
        push_le32(out, sid(""));
        push_le32(out, 0);
        push_le64(out, 0);
        push_le32(out, uint32_t(c.nodes->size()));
        for (const auto& n : *c.nodes) {
            out.push_back(n.level);
            out.push_back(0);
            push_le16(out, 1);
            push_le32(out, sid(n.type));
            push_le32(out, sid(n.name));
            push_le32(out, uint32_t(n.byte_size));
            push_le32(out, n.meta_flag);
        }
    }
    return out;
}

struct ObjSpec {
    int32_t class_id;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> build_ggm(const std::vector<ObjSpec>& objs) {
    std::vector<uint8_t> meta;
    const char* ver = "6000.3.23f1";
    meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
    push_le32(meta, 5);
    meta.push_back(0);  // enable_type_tree = false (uses schema)
    push_le32(meta, uint32_t(objs.size()));
    for (const auto& o : objs) {
        push_le32(meta, uint32_t(o.class_id));
        meta.push_back(0);
        meta.push_back(0xFF);
        meta.push_back(0xFF);
        for (int i = 0; i < 16; i++) meta.push_back(0);
    }
    push_le32(meta, uint32_t(objs.size()));
    while (meta.size() % 4) meta.push_back(0);

    uint32_t rel_off = 0;
    std::vector<uint8_t> payload_blob;
    for (size_t i = 0; i < objs.size(); i++) {
        push_le64(meta, int64_t(i + 1));
        push_le32(meta, rel_off);
        push_le32(meta, uint32_t(objs[i].payload.size()));
        push_le32(meta, uint32_t(i));
        payload_blob.insert(payload_blob.end(), objs[i].payload.begin(), objs[i].payload.end());
        rel_off += uint32_t(objs[i].payload.size());
    }
    push_le32(meta, 0);  // scripts
    push_le32(meta, 0);  // externals
    meta.push_back(0);   // user_info

    const uint32_t header_size = 20;
    const uint32_t data_offset = (header_size + uint32_t(meta.size()) + 15u) & ~15u;
    const uint32_t file_size = data_offset + uint32_t(payload_blob.size());

    std::vector<uint8_t> file;
    push_be32(file, uint32_t(meta.size()));
    push_be32(file, file_size);
    push_be32(file, 17);
    push_be32(file, data_offset);
    file.push_back(0);
    file.push_back(0);
    file.push_back(0);
    file.push_back(0);
    file.insert(file.end(), meta.begin(), meta.end());
    file.resize(data_offset, 0);
    file.insert(file.end(), payload_blob.begin(), payload_blob.end());
    return file;
}

std::vector<uint8_t> make_tag_manager() {
    std::vector<uint8_t> b;
    // tags: ["Rock", "Wood"]
    push_le32(b, 2);
    push_unity_str(b, "Rock");
    push_unity_str(b, "Wood");
    // layers: ["Default"]
    push_le32(b, 1);
    push_unity_str(b, "Default");
    // m_SortingLayers: Background (4227869939), Default (0), UI (1732545789)
    push_le32(b, 3);
    push_unity_str(b, "Background");
    push_le32(b, 4227869939u);
    push_unity_str(b, "Default");
    push_le32(b, 0u);
    push_unity_str(b, "UI");
    push_le32(b, 1732545789u);
    return b;
}

std::vector<uint8_t> make_player_settings(bool corrupt_late_string, const char* company = "StudioX",
                                          const char* product = "GameY") {
    std::vector<uint8_t> b;
    push_unity_str(b, company);
    push_unity_str(b, product);
    push_le32(b, 1920);
    push_le32(b, 1080);
    push_le32(b, 1);  // Linear
    b.push_back(1);   // runInBackground = true
    while (b.size() % 4) b.push_back(0);
    if (corrupt_late_string) {
        // Mimic 6000.3.23f1 drift: absurd string length at macAppStoreCategory causing EOF fail.
        push_le32(b, 0x01000100u);
    } else {
        push_unity_str(b, "games.action");
        push_le32(b, 3);  // fullscreenMode = 3
    }
    return b;
}

// GraphicsSettings' three tiers: (hdrMode, useHDR) each, plus transparency sort mode & axis.
std::vector<uint8_t> make_graphics_settings(const int32_t hdr_mode[3], const bool use_hdr[3],
                                            int32_t sort_mode = 0, float ax = 0.0f, float ay = 0.0f, float az = 1.0f) {
    std::vector<uint8_t> b;
    for (int i = 0; i < 3; i++) {
        push_le32(b, 1);  // renderingPath: Forward
        push_le32(b, uint32_t(hdr_mode[i]));
        push_le32(b, 25);  // realtimeGICPUUsage
        b.push_back(1);
        b.push_back(0);
        b.push_back(1);
        b.push_back(use_hdr[i] ? 1 : 0);
    }
    push_le32(b, uint32_t(sort_mode));
    auto push_f32 = [&](float v) {
        uint32_t u = 0;
        std::memcpy(&u, &v, 4);
        push_le32(b, u);
    };
    push_f32(ax);
    push_f32(ay);
    push_f32(az);
    return b;
}

void run_unit_tests() {
    {
        Settings s;
        expect(!s.select_quality(1, 2, 7) && s.vsync_count == 1, "missing quality profiles keep defaults");
        s.quality_levels = {{"Low", 0, 1, 15, 0}, {"High", 1, 10, 100, 2}};
        s.quality_levels[1].cascades = {4, 1, 3, 0.25f, {0.1f, 0.3f, 0.6f}};
        s.shadow_distance = 15;
        s.anisotropic_filtering = 0;
        expect(s.select_quality(2, 0, 1) && s.quality_level == 1 && s.quality_name == "High" &&
                   s.vsync_count == 1 && s.pixel_light_count == 10 && s.shadow_distance == 100,
               "quality index clamps high");
        expect(s.cascades.count == 4 && s.cascades.resolution == 3 && s.cascades.split4.z == 0.6f,
               "profile applies its directional cascade settings");
        s.cascades.count = 2;
        s.shadow_distance = 42.5f;
        expect(s.anisotropic_filtering == 2, "high profile forces anisotropic filtering");
        s.anisotropic_filtering = 1;
        expect(s.select_quality(1, 2, 17) && s.vsync_count == 2 && s.pixel_light_count == 17 && s.shadow_distance == 42.5f,
               "reselecting the current level keeps script overrides");
        expect(s.select_quality(-1, 2, 17) && s.quality_level == 0 && s.vsync_count == 0 && s.pixel_light_count == 1 &&
                   s.shadow_distance == 15 && s.anisotropic_filtering == 0 && s.cascades.count == 1,
               "quality index clamps low");
        expect(s.select_quality(1, 0, 1) && s.vsync_count == 2 && s.pixel_light_count == 17 &&
                   s.shadow_distance == 42.5f && s.anisotropic_filtering == 1 && s.cascades.count == 2,
               "switching back restores overrides for that profile");
    }
    const std::vector<uint8_t> schema_bytes = build_schema();

    // 0. Several schema folders (a port's own, then the shared one): each version is looked up exactly in every
    // folder before any fallback, so a port folder holding only another version can't hide the shared exact one.
    {
        MapFileSystem fs;
        fs.add("port/6000.0.51f1.bin", schema_bytes);
        fs.add("shared/6000.3.23f1.bin", schema_bytes);
        SchemaSet set(fs, "port;shared");
        expect(set.get("6000.0.51f1") && set.exact("6000.0.51f1"), "schema folders: the port's exact version");
        expect(set.get("6000.3.23f1") && set.exact("6000.3.23f1"),
               "schema folders: the shared exact version after the port's other version loaded");
        expect(set.get("2019.4.0f1") && !set.exact("2019.4.0f1"), "schema folders: a missing version falls back");
        SchemaSet one(fs, "shared");
        expect(one.get("6000.3.23f1") && one.exact("6000.3.23f1"), "schema folders: a single folder as before");
    }

    // 0b. A fallback within one release (e.g. built-in resources from 6000.3.19f1 with data from 6000.3.23f1) is a
    // note, not a warning; across releases it stays a warning.
    {
        expect(SchemaSet::same_release("6000.3.19f1", "6000.3.23f1"), "same release: 6000.3.19f1 and 6000.3.23f1");
        expect(!SchemaSet::same_release("6000.0.51f1", "6000.3.23f1") && !SchemaSet::same_release("6000", "6000"),
               "not the same release: another minor, or no minor");
        radical::log_open("settings_test_schema.log");
        MapFileSystem fs;
        fs.add("shared/6000.3.23f1.bin", schema_bytes);
        SchemaSet set(fs, "shared");
        expect(set.get("6000.3.23f1") != nullptr, "the exact schema loads");
        expect(set.get("6000.3.19f1") && !set.exact("6000.3.19f1"), "6000.3.19f1 falls back to 6000.3.23f1");
        expect(set.get("2019.4.0f1") && !set.exact("2019.4.0f1"), "2019.4.0f1 falls back too");
        radical::log_flush();
        std::ifstream in("settings_test_schema.log");
        std::stringstream text;
        text << in.rdbuf();
        const std::string log = text.str();
        auto line_of = [&](const char* needle) {
            const size_t at = log.find(needle);
            if (at == std::string::npos) return std::string();
            const size_t begin = log.rfind('\n', at) == std::string::npos ? 0 : log.rfind('\n', at) + 1;
            return log.substr(begin, log.find('\n', at) - begin);
        };
        const std::string same = line_of("no schema for Unity 6000.3.19f1");
        const std::string other = line_of("no schema for Unity 2019.4.0f1");
        expect(!same.empty() && same[0] == 'I', "a same-release fallback logs an info line");
        expect(!other.empty() && other[0] == 'W', "a fallback across releases logs a warning");
    }

    // 1. Full PlayerSettings + TagManager m_SortingLayers.
    {
        MapFileSystem fs;
        fs.add("schemas/6000.3.23f1.bin", schema_bytes);
        fs.add("data/globalgamemanagers", build_ggm({
            {129, make_player_settings(false)},
            {78, make_tag_manager()},
        }));
        AssetDatabase db(fs, "data", "schemas");
        Settings s = read_settings(db);
        expect(s.loaded, "full: loaded");
        expect(s.company_name == "StudioX", "full: company_name");
        expect(s.product_name == "GameY", "full: product_name");
        expect(s.default_screen_width == 1920 && s.default_screen_height == 1080, "full: default screen");
        expect(s.active_color_space == 1, "full: Linear color space");
        expect(s.run_in_background == true, "full: runInBackground");
        expect(s.fullscreen_mode == 3, "full: fullscreenMode");
        expect(s.tags.size() == 2 && s.tags[0] == "Rock" && s.tags[1] == "Wood", "full: tags");
        expect(s.sorting_layers.size() == 3, "full: 3 sorting layers");
        if (s.sorting_layers.size() == 3) {
            expect(s.sorting_layers[0].name == "Background" && s.sorting_layers[0].unique_id == 4227869939u &&
                       s.sorting_layers[0].order == 0,
                   "full: sorting layer 0");
            expect(s.sorting_layers[1].name == "Default" && s.sorting_layers[1].unique_id == 0u &&
                       s.sorting_layers[1].order == 1,
                   "full: sorting layer 1");
            expect(s.sorting_layers[2].name == "UI" && s.sorting_layers[2].unique_id == 1732545789u &&
                       s.sorting_layers[2].order == 2,
                   "full: sorting layer 2");
        }
        expect(sorting_layer_order(s, 4227869939u) == 0, "sorting_layer_order(Background) == 0");
        expect(sorting_layer_order(s, 0u) == 1, "sorting_layer_order(Default) == 1");
        expect(sorting_layer_order(s, 1732545789u) == 2, "sorting_layer_order(UI) == 2");
        expect(sorting_layer_order(s, 999999u) == 1, "sorting_layer_order(unknown) falls back to Default order 1");
    }

    // 2. Partial/drifted PlayerSettings (6000.3.23f1 style) + app.info (with UTF-8 BOM and CRLF).
    {
        MapFileSystem fs;
        fs.add("schemas/6000.3.23f1.bin", schema_bytes);
        fs.add("data/globalgamemanagers", build_ggm({
            {129, make_player_settings(true)},
            {78, make_tag_manager()},
        }));
        fs.add_text("data/app.info", "\xEF\xBB\xBF" "Example Studio\r\nExample Game\r\n");
        AssetDatabase db(fs, "data", "schemas");
        Settings s = read_settings(db);
        expect(s.company_name == "Example Studio", "partial+app.info: company from app.info");
        expect(s.product_name == "Example Game", "partial+app.info: product from app.info");
        expect(s.default_screen_width == 1920 && s.default_screen_height == 1080,
               "partial+app.info: screen dimensions preserved before drift");
        expect(s.active_color_space == 1, "partial+app.info: activeColorSpace preserved before drift");
        expect(s.run_in_background == true, "partial+app.info: runInBackground preserved before drift");
        expect(s.fullscreen_mode == 1, "partial+app.info: unread trailing field keeps default");
        expect(s.sorting_layers.size() == 3, "partial+app.info: sorting layers still loaded");
    }

    // 2b. GraphicsSettings: the desktop tier (Tier3) decides, not Tier1; no GraphicsSettings keeps FP16 with HDR on.
    {
        MapFileSystem fs;
        fs.add("schemas/6000.3.23f1.bin", schema_bytes);
        const int32_t modes[3] = {1, 1, 2};
        const bool on[3] = {false, true, true};
        fs.add("data/globalgamemanagers", build_ggm({
            {129, make_player_settings(false)},
            {30, make_graphics_settings(modes, on, 3, 0.0f, 1.0f, -0.25f)},
        }));
        AssetDatabase db(fs, "data", "schemas");
        Settings s = read_settings(db);
        expect(s.tier_hdr_mode == 2, "graphics: Tier3's hdrMode R11G11B10");
        expect(s.tier_use_hdr, "graphics: Tier3's useHDR");
        expect(s.transparency_sort_mode == 3, "graphics: m_TransparencySortMode CustomAxis");
        expect(s.transparency_sort_axis.x == 0.0f && s.transparency_sort_axis.y == 1.0f &&
                   s.transparency_sort_axis.z == -0.25f,
               "graphics: m_TransparencySortAxis deserialized");

        MapFileSystem fs2;
        fs2.add("schemas/6000.3.23f1.bin", schema_bytes);
        const int32_t modes2[3] = {2, 2, 1};
        const bool off[3] = {true, true, false};
        fs2.add("data/globalgamemanagers", build_ggm({{30, make_graphics_settings(modes2, off, 2, 0.0f, 0.0f, 1.0f)}}));
        AssetDatabase db2(fs2, "data", "schemas");
        Settings s2 = read_settings(db2);
        expect(s2.tier_hdr_mode == 1 && !s2.tier_use_hdr, "graphics: Tier3's FP16 with HDR off");
        expect(s2.transparency_sort_mode == 2, "graphics: m_TransparencySortMode Orthographic");

        MapFileSystem fs3;
        fs3.add("schemas/6000.3.23f1.bin", schema_bytes);
        fs3.add("data/globalgamemanagers", build_ggm({{129, make_player_settings(false)}}));
        AssetDatabase db3(fs3, "data", "schemas");
        Settings s3 = read_settings(db3);
        expect(s3.tier_hdr_mode == 1 && s3.tier_use_hdr, "graphics: none keeps FP16 with HDR on");
        expect(s3.transparency_sort_mode == 0 && s3.transparency_sort_axis.x == 0.0f &&
                   s3.transparency_sort_axis.y == 0.0f && s3.transparency_sort_axis.z == 1.0f,
               "graphics: none keeps Default sort mode and (0,0,1) axis");
    }

    // 3. Missing PlayerSettings object altogether -> pure app.info fallback.
    {
        MapFileSystem fs;
        fs.add("schemas/6000.3.23f1.bin", schema_bytes);
        fs.add("data/globalgamemanagers", build_ggm({
            {78, make_tag_manager()},
        }));
        fs.add_text("data/app.info", "FallbackCo\nFallbackProd\n");
        AssetDatabase db(fs, "data", "schemas");
        Settings s = read_settings(db);
        expect(s.company_name == "FallbackCo", "missing PS: company from app.info");
        expect(s.product_name == "FallbackProd", "missing PS: product from app.info");
        expect(s.default_screen_width == 1024 && s.default_screen_height == 768,
               "missing PS: default screen dimensions kept");
        expect(s.sorting_layers.size() == 3, "missing PS: sorting layers loaded");
    }

    // 4. Full PlayerSettings succeeds (ps_full == true) with empty companyName -> per-field app.info fallback.
    {
        MapFileSystem fs;
        fs.add("schemas/6000.3.23f1.bin", schema_bytes);
        fs.add("data/globalgamemanagers", build_ggm({
            {129, make_player_settings(false, "", "GameY")},
            {78, make_tag_manager()},
        }));
        fs.add_text("data/app.info", "AppInfoCo\nAppInfoProd\n");
        AssetDatabase db(fs, "data", "schemas");
        Settings s = read_settings(db);
        expect(s.company_name == "AppInfoCo", "full+empty company: falls back to app.info");
        expect(s.product_name == "GameY", "full+empty company: keeps non-empty PlayerSettings productName");
        expect(s.fullscreen_mode == 3, "full+empty company: keeps full PlayerSettings fields");
    }

    // 5. AssetDatabase::discover_shared() opens shared/global files without eagerly opening level* scene files.
    {
        std::vector<uint8_t> bs_payload;
        push_le32(bs_payload, 2);
        push_unity_str(bs_payload, "Assets/Scene0.unity");
        push_unity_str(bs_payload, "Assets/Scene1.unity");

        const auto empty_file = build_ggm({});
        MapFileSystem fs;
        fs.add("schemas/6000.3.23f1.bin", schema_bytes);
        fs.add("data/globalgamemanagers", build_ggm({{141, bs_payload}}));
        fs.add("data/globalgamemanagers.assets", empty_file);
        fs.add("data/resources.assets", empty_file);
        fs.add("data/sharedassets0.assets", empty_file);
        fs.add("data/sharedassets1.assets", empty_file);
        fs.add("data/level0", empty_file);
        fs.add("data/level1", empty_file);

        auto has_file = [](const AssetDatabase& db, const char* name) {
            for (const SerializedFile* f : db.files())
                if (f->name() == name) return true;
            return false;
        };

        AssetDatabase db(fs, "data", "schemas");
        expect(db.file("globalgamemanagers") != nullptr, "lazy open: globalgamemanagers opens");
        expect(db.files().size() == 1, "lazy open: only globalgamemanagers opened initially");

        const size_t n1 = db.discover_shared();
        expect(n1 == 5, "discover_shared: opens ggm + ggm.assets + resources + sharedassets0..1");
        expect(has_file(db, "sharedassets0.assets") && has_file(db, "sharedassets1.assets") &&
                   has_file(db, "resources.assets") && has_file(db, "globalgamemanagers.assets"),
               "discover_shared: all shared asset files opened");
        expect(!has_file(db, "level0") && !has_file(db, "level1"),
               "discover_shared: level* scene files stay unopened");
        expect(db.discover_shared() == 5, "discover_shared: idempotent on repeat call");

        expect(db.file("level0") != nullptr, "lazy open: level0 opens on demand");
        expect(has_file(db, "level0") && !has_file(db, "level1"),
               "lazy open: level1 still unopened after level0 loads");

        const size_t n2 = db.discover();
        expect(n2 == 7 && has_file(db, "level1"), "discover: opens remaining level* files");
    }

    // 6. Releasing a level file's object table reclaims index memory + evicts its cache entries, and reloads cleanly.
    {
        std::vector<uint8_t> bs_payload;
        push_le32(bs_payload, 1);
        push_unity_str(bs_payload, "Assets/Scene0.unity");
        const auto lvl_file = build_ggm({{141, bs_payload}});

        MapFileSystem fs;
        fs.add("schemas/6000.3.23f1.bin", schema_bytes);
        fs.add("data/globalgamemanagers", lvl_file);
        fs.add("data/level0", lvl_file);

        AssetDatabase db(fs, "data", "schemas");
        SerializedFile* ggm = db.file("globalgamemanagers");
        SerializedFile* lvl0 = db.file("level0");
        expect(ggm && lvl0 && lvl0->objects().size() == 1, "release_object_table: level0 opens with 1 object");

        const int64_t pid = lvl0->objects()[0].path_id;
        const auto* ggm_bs = db.get<unity::BuildSettings>(ObjectHandle{ggm, &ggm->objects()[0]});
        const auto* lvl_bs = db.get<unity::BuildSettings>(ObjectHandle{lvl0, &lvl0->objects()[0]});
        expect(ggm_bs && lvl_bs && lvl_bs->scenes.size() == 1 && lvl_bs->scenes[0] == "Assets/Scene0.unity",
               "release_object_table: cached decode works before release");
        expect(lvl0->memory_stats().index.requested > 0, "release_object_table: non-zero index memory before release");
        const size_t cache_before = db.memory_stats().cached_objects;

        db.release_object_table(lvl0);
        expect(lvl0->object_table_released() && lvl0->objects().empty(),
               "release_object_table: clears objects vector and marks released");
        expect(lvl0->memory_stats().index.requested == 0, "release_object_table: index memory drops to 0");
        expect(db.memory_stats().cached_objects + 1 == cache_before,
               "release_object_table: evicts level0 cache entry while keeping ggm entry");
        expect(db.get<unity::BuildSettings>(ObjectHandle{ggm, &ggm->objects()[0]}) == ggm_bs,
               "release_object_table: ggm cache entry remains intact");

        std::string err;
        expect(lvl0->ensure_object_table(&err), "release_object_table: ensure_object_table reloads cleanly");
        expect(!lvl0->object_table_released() && lvl0->objects().size() == 1,
               "release_object_table: reloaded object count matches");
        const ObjectInfo* reloaded = lvl0->find(pid);
        expect(reloaded != nullptr, "release_object_table: find(path_id) succeeds after reload");
        const auto* lvl_bs2 = reloaded ? db.get<unity::BuildSettings>(ObjectHandle{lvl0, reloaded}) : nullptr;
        expect(lvl_bs2 && lvl_bs2->scenes.size() == 1 && lvl_bs2->scenes[0] == "Assets/Scene0.unity",
               "release_object_table: decoded object matches after reload");
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::strcmp(argv[1], "--smoke") == 0) {
        AssetDatabase db(default_file_system(), argv[2], argv[3]);
        Settings s = read_settings(db);
        std::printf("company=%s\nproduct=%s\nscreen=%dx%d\ncolor_space=%d\nsorting_layers=%zu\nscenes=%zu\n",
                    s.company_name.c_str(), s.product_name.c_str(), s.default_screen_width, s.default_screen_height,
                    s.active_color_space, s.sorting_layers.size(), s.scenes.size());
        for (const auto& sl : s.sorting_layers) {
            std::printf("  layer[%d] id=%u name=%s\n", sl.order, sl.unique_id, sl.name.c_str());
        }
        return (s.loaded && !s.company_name.empty() && !s.product_name.empty() && !s.sorting_layers.empty()) ? 0 : 1;
    }

    run_unit_tests();
    std::printf("settings tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
