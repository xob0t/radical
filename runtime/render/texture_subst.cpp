// Texture substitution: render/texture_subst.h, docs/texture-subst.md.
#include "render/texture_subst.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <memory>
#include <atomic>
#include <mutex>
#include <unordered_map>

#include <lz4.h>

#include "core/log.h"
#include "core/platform.h"
#include "core/sha256.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/texture_pack_file.h"
#include "render/texture_subst_manifest.h"
#include "serialize/pooled_fs.h"
#include "serialize/prefetch.h"

namespace radical::render::texture_subst {

namespace {

struct State {
    Manifest manifest;
    texture_pack::PackFolder folder;
    std::vector<int> containers;  // PackFolder indices, by manifest container
    std::string digest;           // the manifest's SHA-256, hex
    bool bound = false;           // the data folder requires this very pack (kRequiredName)
    // The run's figures.
    uint64_t loaded = 0, failed = 0, not_listed = 0, stale = 0, checked = 0, approved = 0;
    uint64_t stored_bytes = 0, texel_bytes = 0;
    double read_ms = 0, hash_ms = 0, decode_ms = 0, check_ms = 0;
    // Stored bytes read (and checked against their SHA-256) ahead of load() on another thread (prefetch_stored), by
    // manifest index; load() takes them.
    std::mutex ahead_mu;
    std::unordered_map<long, std::vector<uint8_t>> ahead;
    uint64_t ahead_used = 0;
};
std::unique_ptr<State> g;
std::atomic<size_t> g_ahead_bytes{0};  // State::ahead's bytes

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

bool exists(const std::string& path) {
    // Only whether there is one: the file is then read through its checks. An open that fails for another reason than
    // its absence (out of file descriptors) counts as there, so the read that follows fails and says why: slim data
    // must never run as if it carried no pack.
    errno = 0;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (fp) std::fclose(fp);
    return fp != nullptr || errno != ENOENT;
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
    if (bool(t.flags & kApprovedReadable) != a.is_readable)
        return a.is_readable ? "readable, the pack's not" : "not readable, the pack's approved readable one";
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
    } else if (a.image_data.size != t.data_size && !(g && g->bound && a.image_data.size == 0)) {
        // 0 bytes in data bound to the pack: the stager cut the inline texels out, as it leaves out stream files only
        // listed textures read (docs/texture-subst.md, "Staging without the game's bytes").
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
    s->digest = digest_hex;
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
    const std::string dir = data_dir.empty() ? std::string() : data_dir + (data_dir.back() == '/' ? "" : "/");
    // The pack the data requires, if a stager left bytes out (kRequiredName): 64 hex digits.
    std::string required;
    if (!dir.empty() && exists(dir + kRequiredName)) {
        std::vector<uint8_t> b;
        std::string why;
        if (!texture_pack::read_whole_file(dir + kRequiredName, 256, b, why)) {
            RERROR("texture-subst", "%s%s can't be read (%s)", dir.c_str(), kRequiredName, why.c_str());
            return false;
        }
        for (uint8_t c : b)
            if (!std::isspace(c)) required.push_back(char(std::tolower(c)));
        if (required.size() != 64 || required.find_first_not_of("0123456789abcdef") != std::string::npos) {
            RERROR("texture-subst", "%s%s doesn't hold a SHA-256", dir.c_str(), kRequiredName);
            return false;
        }
    }
    if (explicit_path == "none") {
        if (required.empty()) return true;
        RERROR("texture-subst", "the data was staged without the bytes its texture substitution pack stands in for: "
               "it can't run with none");
        return false;
    }
    std::string path = explicit_path;
    if (path.empty()) {
        if (dir.empty()) return true;
        path = dir + "radical-textures/manifest.bin";
        if (required.empty() && !exists(path)) return true;
        RLOG("texture-subst", "the data folder carries a texture substitution pack: %s", path.c_str());
    }
    if (!open(path)) return false;
    if (!required.empty()) {
        if (g->digest != required) {
            RERROR("texture-subst", "%s is manifest %s; the data requires %s", path.c_str(), g->digest.c_str(),
                   required.c_str());
            g.reset();
            return false;
        }
        g->bound = true;
    }
    return true;
}

void close() { g.reset(); }

const std::string& digest() {
    static const std::string kEmpty;
    return g ? g->digest : kEmpty;
}

bool is_approved_readable_listed(const std::string& file, int64_t path_id) {
    const long i = g ? g->manifest.find(file, path_id) : -1;
    return i >= 0 && (g->manifest.textures[size_t(i)].flags & kApprovedReadable) != 0;
}

bool approved_readable(const std::string& file, int64_t path_id, const serialize::unity::Texture2D& asset) {
    const long i = g ? g->manifest.find(file, path_id) : -1;
    if (i < 0 || !asset.is_readable) return false;
    const Texture& t = g->manifest.textures[size_t(i)];
    const std::string stream_name = t.stream_file < g->manifest.names.size() ? g->manifest.names[t.stream_file] : "";
    return (t.flags & kApprovedReadable) && mismatch(t, stream_name, asset).empty();
}

bool stored_size(const std::string& file, int64_t path_id, int& width, int& height) {
    const long i = g ? g->manifest.find(file, path_id) : -1;
    if (i < 0) return false;
    width = g->manifest.textures[size_t(i)].stored_width;
    height = g->manifest.textures[size_t(i)].stored_height;
    return true;
}

bool stored_desc(const std::string& file, int64_t path_id, int& width, int& height, gfx::Format& format, int& mips) {
    const long i = g ? g->manifest.find(file, path_id) : -1;
    if (i < 0) return false;
    const Texture& t = g->manifest.textures[size_t(i)];
    width = t.stored_width;
    height = t.stored_height;
    format = device_format(t.format);
    mips = std::max(1, int(t.mips));
    return true;
}

Load load(Texture2D& tex, const std::string& file, int64_t path_id, const serialize::unity::Texture2D& asset,
          const SourceHasher& hash_source) {
    if (!g) return Load::NotListed;
    const long i = g->manifest.find(file, path_id);
    if (i < 0) {
        g->not_listed++;
        return Load::NotListed;
    }
    const Texture& t = g->manifest.textures[size_t(i)];
    const std::string stream_name = t.stream_file < g->manifest.names.size() ? g->manifest.names[t.stream_file] : "";
    if (asset.is_readable && !(t.flags & kApprovedReadable)) {
        // The game may read or write its pixels, which stored texels aren't. Only the port can say it doesn't.
        RERROR("texture-subst", "%s (%s %lld): readable; its own data is read", asset.name.c_str(), file.c_str(),
               (long long)path_id);
        g->failed++;
        return Load::Failed;
    }
    std::string differs = mismatch(t, stream_name, asset);
    if (differs.empty() && !g->bound) {
        // Data the pack isn't bound to (a full install): the asset's own texels must be the ones it was made from.
        const double c0 = platform::now();
        uint8_t d[32];
        if (!hash_source || !hash_source(d)) {
            differs = "its own texels can't be read to check";
        } else if (std::memcmp(d, t.source_sha256, 32) != 0) {
            differs = "its texels' SHA-256 " + hex(d, 32);
        }
        g->checked++;
        g->check_ms += (platform::now() - c0) * 1000;
    }
    if (!differs.empty()) {
        // Another build's asset at this key: the pack's texels would be another picture.
        RERROR("texture-subst", "%s (%s %lld): the asset isn't the one the pack was made from (%s); its own data is "
               "read", asset.name.c_str(), file.c_str(), (long long)path_id, differs.c_str());
        g->stale++;
        g->failed++;
        return Load::Failed;
    }
    const double t0 = platform::now();
    std::vector<uint8_t> stored;
    bool checked = false;  // read ahead: prefetch_stored checked their SHA-256
    {
        std::lock_guard<std::mutex> lk(g->ahead_mu);
        auto it = g->ahead.find(i);
        if (it != g->ahead.end()) {
            stored = std::move(it->second);
            g->ahead.erase(it);
            g_ahead_bytes -= stored.size();
            g->ahead_used++;
            checked = true;
        }
    }
    std::string why;
    if (!checked &&
        g->folder.read_at(g->containers[t.container], t.offset, t.stored_size, stored, why) != texture_pack::ReadResult::Ok) {
        RERROR("texture-subst", "%s: stored bytes can't be read (%s)", asset.name.c_str(), why.c_str());
        g->failed++;
        return Load::Failed;
    }
    const double t1 = platform::now();
    if (!checked) serialize::add_this_thread_io_ns(uint64_t((t1 - t0) * 1e9));
    uint8_t digest[32];
    if (!checked) sha256(stored.data(), stored.size(), digest);
    const double t2 = platform::now();
    if (!checked && std::memcmp(digest, t.sha256, 32) != 0) {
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
    if (t.flags & kApprovedReadable) g->approved++;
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
    bump_texture_state_generation();
    // Stored texels aren't the asset's pixels: a readable asset the pack approved becomes not readable now, and not
    // before (a substitution refused above leaves the asset readable, with its own data).
    tex.readable = false;
    return Load::Loaded;
}

long find_listed(const std::string& file, int64_t path_id, uint64_t* stored_bytes) {
    const long i = g ? g->manifest.find(file, path_id) : -1;
    if (i >= 0 && stored_bytes) *stored_bytes = g->manifest.textures[size_t(i)].stored_size;
    return i;
}

bool prefetch_stored(long index, uint64_t gen) {
    if (!g || index < 0 || size_t(index) >= g->manifest.textures.size()) return false;
    {
        std::lock_guard<std::mutex> lk(g->ahead_mu);
        if (g->ahead.count(index)) return true;
    }
    const Texture& t = g->manifest.textures[size_t(index)];
    std::vector<uint8_t> stored;
    std::string why;
    if (g->folder.read_at(g->containers[t.container], t.offset, t.stored_size, stored, why) != texture_pack::ReadResult::Ok)
        return false;
    uint8_t digest[32];
    sha256(stored.data(), stored.size(), digest);
    if (std::memcmp(digest, t.sha256, 32) != 0) return false;  // load() reads them again and says why
    std::lock_guard<std::mutex> lk(g->ahead_mu);
    if (serialize::prefetch::generation().load() != gen) return false;  // cancelled: drop_prefetched may have run
    const size_t n = stored.size();
    if (g->ahead.emplace(index, std::move(stored)).second) g_ahead_bytes += n;
    return true;
}

size_t prefetched_bytes() { return g_ahead_bytes.load(); }

size_t drop_prefetched(const std::unordered_set<long>* keep) {
    if (!g) return 0;
    std::lock_guard<std::mutex> lk(g->ahead_mu);
    size_t n = 0;
    for (auto it = g->ahead.begin(); it != g->ahead.end();) {
        if (keep && keep->count(it->first)) {
            ++it;
            continue;
        }
        n += it->second.size();
        it = g->ahead.erase(it);
    }
    g_ahead_bytes -= n;
    return n;
}

void log_run_end() {
    if (!g) return;
    if (g->ahead_used) RLOG("texture-subst", "run: %llu textures' stored bytes were read ahead (first-use list)",
                            (unsigned long long)g->ahead_used);
    RLOG("texture-subst", "run: %llu textures from the pack (%llu of them readable assets the port approved; %.1f MiB "
         "read, %.1f MiB of texels; %.0f ms reading, %.0f ms SHA-256, %.0f ms decoding), %llu failed (%llu not the "
         "pack's asset), %llu loads of textures it doesn't list; %s, %llu own texels checked in %.0f ms",
         (unsigned long long)g->loaded, (unsigned long long)g->approved, g->stored_bytes / 1048576.0,
         g->texel_bytes / 1048576.0, g->read_ms, g->hash_ms, g->decode_ms, (unsigned long long)g->failed,
         (unsigned long long)g->stale, (unsigned long long)g->not_listed, g->bound ? "bound to the data" : "not bound",
         (unsigned long long)g->checked, g->check_ms);
}

}  // namespace radical::render::texture_subst
