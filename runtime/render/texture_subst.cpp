// Texture substitution: render/texture_subst.h, docs/texture-subst.md.
#include "render/texture_subst.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <memory>

#include <lz4.h>

#include "core/log.h"
#include "core/platform.h"
#include "core/sha256.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/texture_pack_file.h"
#include "render/texture_subst_manifest.h"

namespace radical::render::texture_subst {

namespace {

struct State {
    Manifest manifest;
    texture_pack::PackFolder folder;
    std::vector<int> containers;  // PackFolder indices, by manifest container
    // The run's figures.
    uint64_t loaded = 0, failed = 0, not_listed = 0, stale = 0;
    uint64_t stored_bytes = 0, texel_bytes = 0;
    double read_ms = 0, hash_ms = 0, decode_ms = 0;
};
std::unique_ptr<State> g;

constexpr size_t kManifestLimit = size_t(256) << 20;

void split(const std::string& path, std::string& dir, std::string& name) {
    const size_t s = path.find_last_of("/\\");
    if (s == std::string::npos) {
        dir = ".";
        name = path;
    } else {
        dir = s == 0 ? path.substr(0, 1) : path.substr(0, s);
        name = path.substr(s + 1);
    }
}

gfx::Format device_format(uint8_t f) {
    switch (f) {
        case kDXT1: case kDXT1A: return gfx::Format::BC1;
        case kDXT5: return gfx::Format::BC3;
        case kRGBA4444: return gfx::Format::RGBA4;
        case kRGBA8: return gfx::Format::RGBA8;
        case kA8: return gfx::Format::A8;
        case kR8: return gfx::Format::R8;
        default: return gfx::Format::Unknown;
    }
}

// The asset's own fields against what the pack was made from. Empty if they agree, else the first that doesn't.
std::string mismatch(const Texture& t, const std::string& stream_name, const serialize::unity::Texture2D& a) {
    if (a.name != t.asset_name) return "name '" + a.name + "', the pack's '" + t.asset_name + "'";
    if (uint32_t(a.width) != t.width || uint32_t(a.height) != t.height)
        return "size " + std::to_string(a.width) + "x" + std::to_string(a.height) + ", the pack's " +
               std::to_string(t.width) + "x" + std::to_string(t.height);
    if (a.texture_format != t.texture_format) return "TextureFormat " + std::to_string(a.texture_format);
    if (std::max(1, a.mip_count) != t.mip_count) return "mip count " + std::to_string(a.mip_count);
    if (a.complete_image_size != t.complete_image_size) return "complete image size " + std::to_string(a.complete_image_size);
    const bool streamed = !a.stream_data.empty();
    if (streamed != (t.data_kind == kStream)) return streamed ? "streamed, the pack's inline" : "inline, the pack's streamed";
    if (streamed) {
        if (a.stream_data.path != stream_name) return "stream " + a.stream_data.path + ", the pack's " + stream_name;
        if (a.stream_data.offset != t.data_offset || a.stream_data.size != t.data_size)
            return "stream range " + std::to_string((unsigned long long)a.stream_data.offset) + "+" +
                   std::to_string((unsigned long long)a.stream_data.size);
    } else if (a.image_data.size != t.data_size && a.image_data.size != 0) {  // 0: a stager cut the bytes out
        return "image data of " + std::to_string(a.image_data.size) + " bytes";
    }
    return {};
}

bool open(const std::string& manifest_path) {
    auto s = std::make_unique<State>();
    std::string dir, name, why;
    split(manifest_path, dir, name);
    const double t0 = platform::now();
    if (!s->folder.open(dir, why)) {
        RERROR("texture-subst", "%s: the folder can't be opened (%s)", manifest_path.c_str(), why.c_str());
        return false;
    }
    std::vector<uint8_t> bytes;
    if (s->folder.read_manifest(name, kManifestLimit, bytes, why) != texture_pack::ReadResult::Ok) {
        RERROR("texture-subst", "%s: can't be read (%s)", manifest_path.c_str(), why.c_str());
        return false;
    }
    uint8_t digest[32];
    sha256(bytes.data(), bytes.size(), digest);
    const std::string digest_hex = hex(digest, 32);
    if (!parse(bytes.data(), bytes.size(), s->manifest, why)) {
        RERROR("texture-subst", "%s: %s", manifest_path.c_str(), why.c_str());
        return false;
    }
    uint64_t stored = 0, texels = 0;
    for (const Container& c : s->manifest.containers) {
        const int idx = s->folder.open_container(c.name, c.size, why);
        if (idx < 0) {
            RERROR("texture-subst", "%s: container %s: %s", manifest_path.c_str(), c.name.c_str(), why.c_str());
            return false;
        }
        s->containers.push_back(idx);
        stored += c.size;
    }
    for (const Texture& t : s->manifest.textures) texels += t.texel_bytes;
    RLOG("texture-subst", "%s (SHA-256 %s): build '%s', %zu textures in %zu container(s), %.1f MiB stored, %.1f MiB of "
         "texels; opened in %.1f ms", manifest_path.c_str(), digest_hex.c_str(), s->manifest.build.c_str(),
         s->manifest.textures.size(), s->manifest.containers.size(), stored / 1048576.0, texels / 1048576.0,
         (platform::now() - t0) * 1000);
    g = std::move(s);
    return true;
}

}  // namespace

bool open_for_data(const std::string& data_dir, const std::string& explicit_path) {
    g.reset();
    if (explicit_path == "none") return true;
    if (!explicit_path.empty()) return open(explicit_path);
    if (data_dir.empty()) return true;
    const std::string def = data_dir + (data_dir.back() == '/' ? "" : "/") + "radical-textures/manifest.bin";
    // Only whether there is one: open() reads it through its folder, with every check.
    FILE* fp = std::fopen(def.c_str(), "rb");
    if (!fp) return true;
    std::fclose(fp);
    RLOG("texture-subst", "the data folder carries a texture substitution pack: %s", def.c_str());
    return open(def);
}

Load load(Texture2D& tex, serialize::ObjectHandle h, const serialize::unity::Texture2D& asset) {
    if (!g || !h) return Load::NotListed;
    const long i = g->manifest.find(h.file->name(), h.info->path_id);
    if (i < 0) {
        g->not_listed++;
        return Load::NotListed;
    }
    const Texture& t = g->manifest.textures[size_t(i)];
    const std::string stream_name = t.stream_file < g->manifest.names.size() ? g->manifest.names[t.stream_file] : "";
    const std::string differs = mismatch(t, stream_name, asset);
    if (!differs.empty()) {
        // Another build's asset at this key: the pack's texels would be another picture.
        RERROR("texture-subst", "%s (%s %lld): the asset isn't the one the pack was made from (%s); its own data is "
               "read", asset.name.c_str(), h.file->name().c_str(), (long long)h.info->path_id, differs.c_str());
        g->stale++;
        g->failed++;
        return Load::Failed;
    }
    const double t0 = platform::now();
    std::vector<uint8_t> stored;
    std::string why;
    if (g->folder.read_at(g->containers[t.container], t.offset, t.stored_size, stored, why) != texture_pack::ReadResult::Ok) {
        RERROR("texture-subst", "%s: stored bytes can't be read (%s)", asset.name.c_str(), why.c_str());
        g->failed++;
        return Load::Failed;
    }
    const double t1 = platform::now();
    uint8_t digest[32];
    sha256(stored.data(), stored.size(), digest);
    const double t2 = platform::now();
    if (std::memcmp(digest, t.sha256, 32) != 0) {
        RERROR("texture-subst", "%s: stored bytes' SHA-256 %s isn't the manifest's", asset.name.c_str(), hex(digest, 32).c_str());
        g->failed++;
        return Load::Failed;
    }
    std::vector<uint8_t> texels;
    if (t.codec == kCodecLz4) {
        texels.resize(size_t(t.texel_bytes));
        const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(stored.data()), reinterpret_cast<char*>(texels.data()),
                                          int(stored.size()), int(texels.size()));
        if (n < 0 || uint64_t(n) != t.texel_bytes) {
            RERROR("texture-subst", "%s: LZ4 block decodes to %d bytes, not %llu", asset.name.c_str(), n,
                   (unsigned long long)t.texel_bytes);
            g->failed++;
            return Load::Failed;
        }
        std::vector<uint8_t>().swap(stored);
    } else {
        texels = std::move(stored);
    }
    gfx::Format f = device_format(t.format);
    // A device without RGBA 4444 (D3D11) gets each nibble n as n * 17, the value the GPU would read.
    if (f == gfx::Format::RGBA4) {
        gfx::Device* dev = device();
        gfx::TextureDesc d;
        d.width = t.stored_width;
        d.height = t.stored_height;
        d.format = f;
        if (dev && !dev->texture_supported(d)) {
            const size_t n = texels.size() / 2;
            std::vector<uint8_t> out(n * 4);
            for (size_t k = 0; k < n; k++) {
                const uint16_t v = uint16_t(texels[2 * k] | texels[2 * k + 1] << 8);
                for (int c = 0; c < 4; c++) out[4 * k + c] = uint8_t(((v >> (4 * c)) & 15) * 17);
            }
            texels = std::move(out);
            f = gfx::Format::RGBA8;
        }
    }
    const double t3 = platform::now();
    g->loaded++;
    g->stored_bytes += t.stored_size;
    g->texel_bytes += t.texel_bytes;
    g->read_ms += (t1 - t0) * 1000;
    g->hash_ms += (t2 - t1) * 1000;
    g->decode_ms += (t3 - t2) * 1000;
    tex.pixels = std::move(texels);
    tex.pixel_format = f;
    tex.pixels_have_mips = true;
    tex.pixels_level = 0;
    tex.stored_width = t.stored_width;
    tex.stored_height = t.stored_height;
    tex.stored_mips = t.mips;
    tex.dirty = true;
    return Load::Loaded;
}

void log_run_end() {
    if (!g) return;
    RLOG("texture-subst", "run: %llu textures from the pack (%.1f MiB read, %.1f MiB of texels; %.0f ms reading, %.0f ms "
         "SHA-256, %.0f ms decoding), %llu failed (%llu not the pack's asset), %llu loads of textures it doesn't list",
         (unsigned long long)g->loaded, g->stored_bytes / 1048576.0, g->texel_bytes / 1048576.0, g->read_ms, g->hash_ms,
         g->decode_ms, (unsigned long long)g->failed, (unsigned long long)g->stale, (unsigned long long)g->not_listed);
}

}  // namespace radical::render::texture_subst
