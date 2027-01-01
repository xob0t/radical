// Texture substitution: render/texture_subst.h, docs/texture-subst.md.
#include "render/texture_subst.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>

#include <lz4.h>

#include "core/env_switch.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/sha256.h"
#include "gfx/device.h"
#include "gfx/gxm/gxm_image.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/texture_pack_file.h"
#include "render/texture_subst_manifest.h"
#include "serialize/asset_db.h"
#include "serialize/pooled_fs.h"
#include "serialize/prefetch.h"
#include "core/mutex.h"

namespace radical::render::texture_subst {

namespace {

struct State {
    Manifest manifest;
    uint32_t header_generation = 0;
    uint64_t headers_validated = 0, headers_reused = 0;
    texture_pack::PackFolder folder;
    std::vector<int> containers;  // PackFolder indices, by manifest container
    std::string digest;           // the manifest's SHA-256, hex
    bool bound = false;           // the data folder requires this very pack (kRequiredName)
    bool verify_stored = true;    // check each entry's stored bytes against manifest sha256 (default: !bound)
    // The run's figures.
    uint64_t loaded = 0, failed = 0, not_listed = 0, stale = 0, checked = 0, approved = 0;
    uint64_t stored_bytes = 0, texel_bytes = 0;
    std::atomic<uint64_t> stored_hashes{0}, container_reads{0};
    double read_ms = 0, hash_ms = 0, decode_ms = 0, check_ms = 0;
    // Main-thread scoped sequential read-ahead buffer (SequentialReadScope).
    bool seq_active = false;
    std::vector<ReadSpan> seq_spans;
    size_t seq_cursor = 0;
    uint32_t seq_buf_container = 0;
    uint64_t seq_buf_offset = 0;
    std::vector<uint8_t> seq_buf;
    // What was read (and checked against its SHA-256) ahead of load() on another thread (prefetch_stored), by
    // manifest index; load() takes it. Stored: the stored bytes. Staged (stage_stored): the texels decoded, or the
    // device's memory image of them (gfx::Device::DeviceImageFn). Busy: being staged on the reading thread, which
    // puts the result back unless the entry went meanwhile.
    enum class Kind : uint8_t { Stored, Texels, Image, Busy };
    struct Ahead {
        std::vector<uint8_t> bytes;               // Stored, Texels
        std::unique_ptr<gfx::DeviceImage> image;  // Image
        Kind kind = Kind::Stored;
        size_t size() const { return image ? image->size() : bytes.size(); }
    };
    platform::Mutex ahead_mu;
    std::unordered_map<long, Ahead> ahead;
    uint64_t ahead_used = 0;
    uint64_t staged = 0, staged_used = 0, staged_dropped = 0;  // staged entries made, taken by load(), dropped
    double stage_ms = 0;                                       // the reading thread's decode and layout time
};
std::unique_ptr<State> g;
std::atomic<State*> g_oom_state{nullptr};
std::atomic<size_t> g_ahead_bytes{0};   // State::ahead's stored bytes
std::atomic<size_t> g_staged_bytes{0};  // State::ahead's staged bytes, and what is being staged
std::atomic<gfx::Device::DeviceImageFn> g_image_fn{nullptr};
std::atomic<int64_t (*)()> g_c_heap_probe{&platform::c_heap_free_bytes};

int64_t query_c_heap_free_bytes() {
    auto fn = g_c_heap_probe.load(std::memory_order_relaxed);
    return fn ? fn() : platform::c_heap_free_bytes();
}

// Low-C-heap decode scratch fallback thresholds: when decoding a texture >= 256 KiB (matching Vita's
// 256 KiB CDRAM granule and Texture2D::stream_upload's scratch threshold) while C-heap headroom is
// tighter than heap_need + 8 MiB (or RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS=1), prefer the device's
// temporary decode scratch memory (CDRAM on Vita) instead of allocating a large contiguous C-heap buffer.
constexpr uint64_t kDecodeScratchMinBytes = 256 * 1024;
constexpr int64_t kDecodeLowHeapMargin = int64_t(8) << 20;

bool decode_scratch_always() {
    const char* v = std::getenv("RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS");
    return v && *v && std::strcmp(v, "0") != 0;
}

// Staging (texture_subst.h, stage_held): textures of at least kStageMinBytes of texels, up to the budget in all, while
// the C heap keeps kStageHeapReserve free besides the texture's decode.
constexpr uint64_t kStageMinBytes = 256 * 1024;
constexpr int64_t kStageHeapReserve = int64_t(12) << 20;  // headroom kept above platform reserve (BlockCache keeps 4 MiB + 8 MiB boost)
size_t stage_budget() {
    static const size_t bytes = [] {
        const char* on = std::getenv("RADICAL_TEXTURE_STAGE");
        if (on && std::strcmp(on, "0") == 0) return size_t(0);
        const char* mib = std::getenv("RADICAL_TEXTURE_STAGE_MIB");
        const long v = mib && *mib ? std::strtol(mib, nullptr, 10) : 24;
        return v > 0 && v < 1024 ? size_t(v) << 20 : size_t(0);
    }();
    return bytes;
}

constexpr size_t kManifestLimit = size_t(256) << 20;

// Heap-backed DeviceImage for pre-swizzled textures uploaded via upload_device_image without allocating an uncached
// staging block (ordinary uploads and low-staging-memory fallbacks on GXM). Exposes the first `image_size` bytes so
// any trailing PC mip levels beyond GXM's shorter-side limit are ignored without copying.
class HeapDeviceImage final : public gfx::DeviceImage {
public:
    HeapDeviceImage(std::vector<uint8_t> buf, size_t image_size) : buf_(std::move(buf)) {
        data_ = buf_.data();
        size_ = std::min(image_size, buf_.size());
    }

private:
    std::vector<uint8_t> buf_;
};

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
        case kP4_ABGR: return gfx::Format::P4;
        case kP8_ABGR: return gfx::Format::P8;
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
        const std::string asset_stream = serialize::AssetDatabase::external_name(a.stream_data.path);
        if (asset_stream != stream_name) return "stream " + a.stream_data.path + ", the pack's " + stream_name;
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
    size_t preswizzled = 0;
    for (const Texture& t : s->manifest.textures) {
        texels += t.texel_bytes;
        if (t.layout == kLayoutGxmSwizzled) preswizzled++;
    }
    if (preswizzled) {
        RLOG("texture-subst", "%s (SHA-256 %s): build '%s', %zu textures (%zu GXM-swizzled) in %zu container(s), "
             "%.1f MiB stored, %.1f MiB of texels; opened in %.1f ms", manifest_path.c_str(), digest_hex.c_str(),
             s->manifest.build.c_str(), s->manifest.textures.size(), preswizzled, s->manifest.containers.size(),
             stored / 1048576.0, texels / 1048576.0, (platform::now() - t0) * 1000);
    } else {
        RLOG("texture-subst", "%s (SHA-256 %s): build '%s', %zu textures in %zu container(s), %.1f MiB stored, "
             "%.1f MiB of texels; opened in %.1f ms", manifest_path.c_str(), digest_hex.c_str(),
             s->manifest.build.c_str(), s->manifest.textures.size(), s->manifest.containers.size(),
             stored / 1048576.0, texels / 1048576.0, (platform::now() - t0) * 1000);
    }
    g = std::move(s);
    g_oom_state.store(g.get(), std::memory_order_release);
    return true;
}

}  // namespace

bool open_for_data(const std::string& data_dir, const std::string& explicit_path) {
    close();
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
            close();
            return false;
        }
        g->bound = true;
        // Never reuse a stamp across a close/reopen, even for the same manifest.
        static uint32_t generation = 0;
        if (env_switch("RADICAL_TEXTURE_SUBST_REUSE_HEADER", true) && generation != UINT32_MAX) {
            g->header_generation = ++generation;
            RLOG("texture-subst", "reusing validated headers for non-readable textures in this bound pack");
        } else {
            RLOG("texture-subst", "bound pack header reuse disabled (RADICAL_TEXTURE_SUBST_REUSE_HEADER=0)");
        }
    }
    g->verify_stored = env_switch("RADICAL_TEXTURE_SUBST_VERIFY", !g->bound);
    if (!g->verify_stored) {
        RLOG("texture-subst", "%s: skipping per-texture stored-byte SHA-256 (set RADICAL_TEXTURE_SUBST_VERIFY=1 to verify)",
             g->bound ? "bound pack" : "RADICAL_TEXTURE_SUBST_VERIFY=0");
    }
    return true;
}

void close() {
    drop_prefetched();
    g_oom_state.store(nullptr, std::memory_order_release);
    g.reset();
}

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

bool stored_location(const std::string& file, int64_t path_id, uint32_t& container, uint64_t& offset,
                     uint64_t* stored_size) {
    const long i = g ? g->manifest.find(file, path_id) : -1;
    if (i < 0) return false;
    const Texture& t = g->manifest.textures[size_t(i)];
    container = t.container;
    offset = t.offset;
    if (stored_size) *stored_size = t.stored_size;
    return true;
}

SequentialReadScope::SequentialReadScope(std::vector<ReadSpan> spans) {
    if (!g || g->seq_active || spans.size() < 2) return;
    g->seq_active = true;
    g->seq_spans = std::move(spans);
    g->seq_cursor = 0;
    g->seq_buf_container = 0;
    g->seq_buf_offset = 0;
    g->seq_buf.clear();
    active_ = true;
}

SequentialReadScope::~SequentialReadScope() {
    if (!active_ || !g) return;
    g->seq_active = false;
    std::vector<ReadSpan>().swap(g->seq_spans);
    g->seq_cursor = 0;
    g->seq_buf_container = 0;
    g->seq_buf_offset = 0;
    std::vector<uint8_t>().swap(g->seq_buf);
}

namespace {
constexpr uint64_t kCoalesceGap = 32 * 1024;
constexpr uint64_t kCoalesceMaxSpan = 512 * 1024;

texture_pack::ReadResult read_stored_bytes(State& s, uint32_t container, uint64_t offset, uint64_t size,
                                           std::vector<uint8_t>& out, std::string& why, bool& did_io) {
    did_io = false;
    if (s.seq_active) {
        // Fast path: already inside the coalesced read-ahead buffer from an earlier entry.
        if (!s.seq_buf.empty() && s.seq_buf_container == container && offset >= s.seq_buf_offset &&
            size <= s.seq_buf.size() && (offset - s.seq_buf_offset) <= s.seq_buf.size() - size) {
            const uint8_t* p = s.seq_buf.data() + size_t(offset - s.seq_buf_offset);
            try {
                out.assign(p, p + size_t(size));
            } catch (const std::bad_alloc&) {
                out.clear();
                why = "no memory for its " + std::to_string((unsigned long long)size) + " bytes";
                return texture_pack::ReadResult::NoMemory;
            }
            return texture_pack::ReadResult::Ok;
        }
        // Locate this entry in the remaining sorted plan and coalesce consecutive nearby entries.
        size_t match = s.seq_spans.size();
        for (size_t k = s.seq_cursor; k < s.seq_spans.size(); k++) {
            const ReadSpan& sp = s.seq_spans[k];
            if (sp.container == container && sp.offset == offset && sp.size == size) {
                match = k;
                break;
            }
        }
        if (match < s.seq_spans.size()) {
            s.seq_cursor = match + 1;
            uint64_t span_end = offset + size;
            size_t count = 1;
            while (match + count < s.seq_spans.size()) {
                const ReadSpan& nxt = s.seq_spans[match + count];
                if (nxt.container != container || nxt.offset < span_end) break;
                if (nxt.offset - span_end > kCoalesceGap) break;
                if (nxt.size > kCoalesceMaxSpan || (nxt.offset - offset) > kCoalesceMaxSpan - nxt.size) break;
                span_end = nxt.offset + nxt.size;
                count++;
            }
            if (count >= 2) {
                std::string span_why;
                const texture_pack::ReadResult r =
                    s.folder.read_at(s.containers[container], offset, span_end - offset, s.seq_buf, span_why);
                if (r == texture_pack::ReadResult::Ok) {
                    s.container_reads++;
                    did_io = true;
                    s.seq_buf_container = container;
                    s.seq_buf_offset = offset;
                    try {
                        out.assign(s.seq_buf.data(), s.seq_buf.data() + size_t(size));
                    } catch (const std::bad_alloc&) {
                        out.clear();
                        std::vector<uint8_t>().swap(s.seq_buf);
                        why = "no memory for its " + std::to_string((unsigned long long)size) + " bytes";
                        return texture_pack::ReadResult::NoMemory;
                    }
                    return texture_pack::ReadResult::Ok;
                }
                std::vector<uint8_t>().swap(s.seq_buf);
            }
        }
    }
    const texture_pack::ReadResult r = s.folder.read_at(s.containers[container], offset, size, out, why);
    if (r == texture_pack::ReadResult::Ok) {
        s.container_reads++;
        did_io = true;
    }
    return r;
}
}  // namespace

static Load load_stored(Texture2D& tex, long i, const Texture& t);

void remember_bound_header(Texture2D& tex, const serialize::unity::Texture2D& asset) {
    tex.bound_header = {};
    if (!g || !g->header_generation || asset.is_readable || !tex.source) return;
    const long i = g->manifest.find(tex.source.file->name(), tex.source.path_id);
    if (i < 0) return;
    const Texture& t = g->manifest.textures[size_t(i)];
    const std::string stream_name = t.stream_file < g->manifest.names.size() ? g->manifest.names[t.stream_file] : "";
    if (!mismatch(t, stream_name, asset).empty()) return;
    tex.bound_header = {tex.source.file, g->header_generation, uint32_t(i)};
    g->headers_validated++;
}

Load load_bound_header(Texture2D& tex) {
    const auto& h = tex.bound_header;
    if (!h.generation || !g || h.generation != g->header_generation || h.index >= g->manifest.textures.size() ||
        h.file != tex.source.file || tex.readable || tex.source_loaded || tex.pack_source >= 0)
        return Load::NotListed;
    const Texture& t = g->manifest.textures[h.index];
    if (tex.source.path_id != t.path_id || tex.name != t.asset_name || uint32_t(tex.width) != t.width ||
        uint32_t(tex.height) != t.height || tex.texture_format != t.texture_format || tex.mip_count != t.mip_count)
        return Load::NotListed;
    const Load result = load_stored(tex, long(h.index), t);
    if (result == Load::Loaded) g->headers_reused++;
    return result;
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
        return Load::Refused;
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
        return Load::Mismatch;
    }
    return load_stored(tex, i, t);
}

static Load load_stored(Texture2D& tex, long i, const Texture& t) {
    const double t0 = platform::now();
    std::vector<uint8_t> stored;
    std::unique_ptr<gfx::DeviceImage> image;
    bool checked = false;  // read ahead: prefetch_stored checked their SHA-256
    State::Kind kind = State::Kind::Stored;
    for (int waits = 0;; waits++) {
        std::unique_lock<platform::Mutex> lk(g->ahead_mu);
        auto it = g->ahead.find(i);
        if (it == g->ahead.end()) break;
        if (it->second.kind == State::Kind::Busy) {
            // Being staged on the reading thread: its result is what this would make, sooner. (At most one at a time,
            // tens of milliseconds; after 250 ms it is read here.)
            lk.unlock();
            if (waits >= 250) break;
            platform::sleep_until(platform::now() + 0.001);
            continue;
        }
        kind = it->second.kind;
        const size_t n = it->second.size();
        stored = std::move(it->second.bytes);
        image = std::move(it->second.image);
        g->ahead.erase(it);
        if (kind == State::Kind::Stored) {
            g_ahead_bytes -= n;
        } else {
            g_staged_bytes -= n;
            g->staged_used++;
        }
        g->ahead_used++;
        checked = true;
        break;
    }
    if (kind == State::Kind::Image) {
        // The device's memory image (stage_stored): uploaded as it is (Texture2D::upload_stored).
        g->loaded++;
        if (t.flags & kApprovedReadable) g->approved++;
        g->stored_bytes += t.stored_size;
        g->texel_bytes += t.texel_bytes;
        std::vector<uint8_t>().swap(tex.pixels);
        tex.staged_image = std::move(image);
        tex.staged_image_linear = false;
        tex.pixel_format = device_format(t.format);
        tex.pixels_have_mips = true;
        tex.pixels_level = 0;
        tex.stored_width = t.stored_width;
        tex.stored_height = t.stored_height;
        tex.stored_mips = t.mips;
        tex.dirty = true;
        bump_texture_state_generation();
        tex.readable = false;
        return Load::Loaded;
    }

    gfx::Device* dev = device();
    const int max_side = dev ? std::max(1, dev->max_texture_side()) : 0;
    gfx::Format f = device_format(t.format);
    const bool direct_gxm = (t.layout == kLayoutGxmSwizzled) && dev &&
                            dev->accepts_device_image_input(gfx::Device::DeviceImageInput::GxmSwizzled) &&
                            t.stored_width <= max_side && t.stored_height <= max_side;
    bool needs_cpu_expand = false;
    if (t.layout == kLayoutLinear && (f == gfx::Format::RGBA4 || gfx::is_paletted(f))) {
        gfx::TextureDesc d;
        d.width = t.stored_width;
        d.height = t.stored_height;
        d.mips = t.mips;
        d.format = f;
        if (f == gfx::Format::RGBA4) needs_cpu_expand = (dev && !dev->texture_supported(d));
        else needs_cpu_expand = (!dev || !dev->texture_supported(d));
    }
    const bool can_use_decode_scratch =
        dev && ((t.layout == kLayoutGxmSwizzled && direct_gxm) || (t.layout == kLayoutLinear && !needs_cpu_expand));

    int64_t free_heap = query_c_heap_free_bytes();
    const uint64_t heap_need = (!checked && t.codec == kCodecLz4)
                                   ? (t.texel_bytes <= UINT64_MAX - t.stored_size ? t.texel_bytes + t.stored_size
                                                                                   : UINT64_MAX)
                                   : t.texel_bytes;
    auto check_low_heap = [&](int64_t fh) {
        if (t.texel_bytes < kDecodeScratchMinBytes || fh < 0) return false;
        const uint64_t limit = heap_need <= UINT64_MAX - uint64_t(kDecodeLowHeapMargin)
                                   ? heap_need + uint64_t(kDecodeLowHeapMargin)
                                   : UINT64_MAX;
        return uint64_t(fh) < limit;
    };
    bool low_heap = (kind == State::Kind::Stored) && check_low_heap(free_heap);
    if (low_heap) {
        if (!checked && !g->seq_buf.empty()) std::vector<uint8_t>().swap(g->seq_buf);
        if ((prefetched_bytes() + staged_bytes()) > 0) {
            const size_t dropped = drop_prefetched(nullptr);
            if (dropped > 0) {
                RLOG("texture-subst", "%s: C heap low (%.1f MiB free) before %.2f MiB decode; dropped %.2f MiB read-ahead",
                     t.asset_name.c_str(), free_heap / 1048576.0, t.texel_bytes / 1048576.0, dropped / 1048576.0);
                free_heap = query_c_heap_free_bytes();
                low_heap = check_low_heap(free_heap);
            }
        }
    }
    const bool force_scratch = decode_scratch_always();
    const bool want_scratch = (kind == State::Kind::Stored) && (low_heap || (force_scratch && t.texel_bytes > 0));

    std::vector<uint8_t> texels;
    std::unique_ptr<gfx::DeviceImage> scratch_image;
    bool tried_full_scratch_load = false;
    bool tried_texel_scratch_alloc = false;
    double t1 = t0;
    double t2 = t0;

    enum class ScratchRead { NotUsed, Ok, Failed };
    auto try_scratch_load = [&]() -> ScratchRead {
        if (!can_use_decode_scratch) return ScratchRead::NotUsed;
        if (t.codec == kCodecLz4) {
            if (t.texel_bytes == 0 || t.stored_size == 0 || t.stored_size > uint64_t(INT_MAX) ||
                t.texel_bytes > uint64_t(INT_MAX))
                return ScratchRead::NotUsed;
            tried_full_scratch_load = true;
            std::unique_ptr<gfx::DeviceImage> dst;
            std::unique_ptr<gfx::DeviceImage> src_buf;
            uint8_t* stored_dst = nullptr;
            // Fast path: single combined [decoded | stored] scratch block (one kernel alloc).
            if (t.texel_bytes <= uint64_t(SIZE_MAX) - t.stored_size) {
                const size_t total = size_t(t.texel_bytes + t.stored_size);
                std::unique_ptr<gfx::DeviceImage> img = dev->alloc_texture_decode_scratch(total);
                if (img && img->mutable_data() && img->size() >= total) {
                    dst = std::move(img);
                    stored_dst = dst->mutable_data() + size_t(t.texel_bytes);
                }
            }
            // Fallback when a single combined block doesn't fit (e.g. CDRAM fragmentation):
            // allocate destination decoded scratch and a temporary compressed-bytes scratch
            // separately, releasing `src_buf` immediately after LZ4 decompression.
            if (!dst) {
                std::unique_ptr<gfx::DeviceImage> d = dev->alloc_texture_decode_scratch(size_t(t.texel_bytes));
                if (!d || !d->mutable_data() || d->size() < size_t(t.texel_bytes)) {
                    tried_texel_scratch_alloc = true;
                    return ScratchRead::NotUsed;
                }
                std::unique_ptr<gfx::DeviceImage> s = dev->alloc_texture_decode_scratch(size_t(t.stored_size));
                if (!s || !s->mutable_data() || s->size() < size_t(t.stored_size)) {
                    // Destination alone fit, so leave tried_texel_scratch_alloc false in case
                    // read_stored_bytes() succeeds on the C heap and only texel scratch is needed.
                    return ScratchRead::NotUsed;
                }
                dst = std::move(d);
                src_buf = std::move(s);
                stored_dst = src_buf->mutable_data();
            }
            std::string scratch_why;
            const double r0 = platform::now();
            if (g->folder.read_into(g->containers[t.container], t.offset, t.stored_size, stored_dst, scratch_why) !=
                texture_pack::ReadResult::Ok) {
                RERROR("texture-subst", "%s: stored bytes can't be read (%s)", t.asset_name.c_str(),
                       scratch_why.c_str());
                g->failed++;
                return ScratchRead::Failed;
            }
            g->container_reads++;
            t1 = platform::now();
            serialize::add_this_thread_io_ns(uint64_t((t1 - r0) * 1e9));
            if (g->verify_stored) {
                uint8_t digest[32];
                sha256(stored_dst, size_t(t.stored_size), digest);
                g->stored_hashes++;
                t2 = platform::now();
                if (std::memcmp(digest, t.sha256, 32) != 0) {
                    RERROR("texture-subst", "%s: stored bytes' SHA-256 %s isn't the manifest's", t.asset_name.c_str(),
                           hex(digest, 32).c_str());
                    g->failed++;
                    return ScratchRead::Failed;
                }
            } else {
                t2 = t1;
            }
            const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(stored_dst),
                                              reinterpret_cast<char*>(dst->mutable_data()),
                                              int(t.stored_size), int(t.texel_bytes));
            src_buf.reset();  // Release compressed-bytes scratch immediately after decompression.
            if (n < 0 || uint64_t(n) != t.texel_bytes) {
                RERROR("texture-subst", "%s: LZ4 block decodes to %d bytes, not %llu", t.asset_name.c_str(), n,
                       (unsigned long long)t.texel_bytes);
                g->failed++;
                return ScratchRead::Failed;
            }
            dst->truncate(size_t(t.texel_bytes));
            scratch_image = std::move(dst);
            RLOG("texture-subst", "%s: decoded %.2f MiB via device scratch (C heap free %.1f MiB)",
                 t.asset_name.c_str(), t.texel_bytes / 1048576.0,
                 free_heap >= 0 ? free_heap / 1048576.0 : -1.0);
            return ScratchRead::Ok;
        }
        if (t.codec == kCodecNone) {
            if (t.texel_bytes == 0 || t.stored_size != t.texel_bytes || t.texel_bytes > uint64_t(SIZE_MAX))
                return ScratchRead::NotUsed;
            tried_full_scratch_load = true;
            tried_texel_scratch_alloc = true;
            std::unique_ptr<gfx::DeviceImage> img = dev->alloc_texture_decode_scratch(size_t(t.texel_bytes));
            if (!img || !img->mutable_data() || img->size() < size_t(t.texel_bytes)) return ScratchRead::NotUsed;
            std::string scratch_why;
            const double r0 = platform::now();
            if (g->folder.read_into(g->containers[t.container], t.offset, t.stored_size, img->mutable_data(),
                                    scratch_why) != texture_pack::ReadResult::Ok) {
                RERROR("texture-subst", "%s: stored bytes can't be read (%s)", t.asset_name.c_str(),
                       scratch_why.c_str());
                g->failed++;
                return ScratchRead::Failed;
            }
            g->container_reads++;
            t1 = platform::now();
            serialize::add_this_thread_io_ns(uint64_t((t1 - r0) * 1e9));
            if (g->verify_stored) {
                uint8_t digest[32];
                sha256(img->mutable_data(), size_t(t.stored_size), digest);
                g->stored_hashes++;
                t2 = platform::now();
                if (std::memcmp(digest, t.sha256, 32) != 0) {
                    RERROR("texture-subst", "%s: stored bytes' SHA-256 %s isn't the manifest's", t.asset_name.c_str(),
                           hex(digest, 32).c_str());
                    g->failed++;
                    return ScratchRead::Failed;
                }
            } else {
                t2 = t1;
            }
            img->truncate(size_t(t.texel_bytes));
            scratch_image = std::move(img);
            RLOG("texture-subst", "%s: read %.2f MiB via device scratch (C heap free %.1f MiB)",
                 t.asset_name.c_str(), t.texel_bytes / 1048576.0,
                 free_heap >= 0 ? free_heap / 1048576.0 : -1.0);
            return ScratchRead::Ok;
        }
        return ScratchRead::NotUsed;
    };

    if (!checked && want_scratch && can_use_decode_scratch) {
        const ScratchRead sr = try_scratch_load();
        if (sr == ScratchRead::Failed) return Load::Failed;
    }

    if (!scratch_image) {
        std::string why;
        bool did_io = false;
        if (!checked) {
            const texture_pack::ReadResult rr =
                read_stored_bytes(*g, t.container, t.offset, t.stored_size, stored, why, did_io);
            if (rr == texture_pack::ReadResult::NoMemory) {
                std::vector<uint8_t>().swap(g->seq_buf);
                drop_prefetched(nullptr);
                free_heap = query_c_heap_free_bytes();
                if (can_use_decode_scratch && !tried_full_scratch_load) {
                    const ScratchRead sr = try_scratch_load();
                    if (sr == ScratchRead::Failed) return Load::Failed;
                }
                if (!scratch_image) {
                    RERROR("texture-subst", "%s: stored bytes can't be read (%s)", t.asset_name.c_str(), why.c_str());
                    g->failed++;
                    return Load::Failed;
                }
            } else if (rr != texture_pack::ReadResult::Ok) {
                RERROR("texture-subst", "%s: stored bytes can't be read (%s)", t.asset_name.c_str(), why.c_str());
                g->failed++;
                return Load::Failed;
            }
        }
        if (!scratch_image) {
            t1 = platform::now();
            if (!checked && did_io) serialize::add_this_thread_io_ns(uint64_t((t1 - t0) * 1e9));
            const bool do_verify = !checked && g->verify_stored;
            uint8_t digest[32];
            if (do_verify) {
                sha256(stored.data(), stored.size(), digest);
                g->stored_hashes++;
            }
            t2 = platform::now();
            if (do_verify && std::memcmp(digest, t.sha256, 32) != 0) {
                RERROR("texture-subst", "%s: stored bytes' SHA-256 %s isn't the manifest's", t.asset_name.c_str(),
                       hex(digest, 32).c_str());
                g->failed++;
                return Load::Failed;
            }
            if (kind == State::Kind::Texels) {
                texels = std::move(stored);  // decoded ahead (stage_stored)
            } else if (t.codec == kCodecLz4) {
                if (want_scratch && can_use_decode_scratch && !tried_texel_scratch_alloc) {
                    tried_texel_scratch_alloc = true;
                    scratch_image = dev->alloc_texture_decode_scratch(size_t(t.texel_bytes));
                    if (scratch_image &&
                        (!scratch_image->mutable_data() || scratch_image->size() < size_t(t.texel_bytes))) {
                        scratch_image.reset();
                    }
                }
                if (!scratch_image) {
                    bool oom = false;
                    try {
                        texels.resize(size_t(t.texel_bytes));
                    } catch (const std::bad_alloc&) {
                        std::vector<uint8_t>().swap(texels);
                        oom = true;
                    }
                    if (oom) {
                        std::vector<uint8_t>().swap(g->seq_buf);
                        drop_prefetched(nullptr);
                        free_heap = query_c_heap_free_bytes();
                        if (can_use_decode_scratch && !tried_texel_scratch_alloc) {
                            tried_texel_scratch_alloc = true;
                            scratch_image = dev->alloc_texture_decode_scratch(size_t(t.texel_bytes));
                            if (scratch_image &&
                                (!scratch_image->mutable_data() || scratch_image->size() < size_t(t.texel_bytes))) {
                                scratch_image.reset();
                            }
                        }
                        if (!scratch_image) {
                            RERROR("texture-subst", "%s: out of memory allocating %llu texel bytes",
                                   t.asset_name.c_str(), (unsigned long long)t.texel_bytes);
                            g->failed++;
                            return Load::Failed;
                        }
                    }
                }
                if (scratch_image) {
                    const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(stored.data()),
                                                      reinterpret_cast<char*>(scratch_image->mutable_data()),
                                                      int(stored.size()), int(t.texel_bytes));
                    if (n < 0 || uint64_t(n) != t.texel_bytes) {
                        RERROR("texture-subst", "%s: LZ4 block decodes to %d bytes, not %llu", t.asset_name.c_str(), n,
                               (unsigned long long)t.texel_bytes);
                        g->failed++;
                        return Load::Failed;
                    }
                    scratch_image->truncate(size_t(t.texel_bytes));
                    std::vector<uint8_t>().swap(stored);
                    RLOG("texture-subst", "%s: decoded %.2f MiB via device scratch (C heap free %.1f MiB)",
                         t.asset_name.c_str(), t.texel_bytes / 1048576.0,
                         free_heap >= 0 ? free_heap / 1048576.0 : -1.0);
                } else {
                    const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(stored.data()),
                                                      reinterpret_cast<char*>(texels.data()), int(stored.size()),
                                                      int(texels.size()));
                    if (n < 0 || uint64_t(n) != t.texel_bytes) {
                        RERROR("texture-subst", "%s: LZ4 block decodes to %d bytes, not %llu", t.asset_name.c_str(), n,
                               (unsigned long long)t.texel_bytes);
                        g->failed++;
                        return Load::Failed;
                    }
                    std::vector<uint8_t>().swap(stored);
                }
            } else {
                texels = std::move(stored);
            }
        }
    }
    std::unique_ptr<gfx::DeviceImage> direct_image;
    bool direct_image_linear = false;
    if (scratch_image) {
        if (t.layout == kLayoutGxmSwizzled) {
            const size_t eb = gfx::format_bytes(f);
            const size_t gxm_bytes =
                gfx::gxm::swizzled_image_bytes(t.stored_width, t.stored_height, std::max(1, int(t.mips)), true, eb);
            if (!gxm_bytes || scratch_image->size() < gxm_bytes) {
                RERROR("texture-subst", "%s: invalid pre-swizzled DXT payload (%zu bytes for %ux%u mips %u)",
                       t.asset_name.c_str(), scratch_image->size(), unsigned(t.stored_width), unsigned(t.stored_height),
                       unsigned(t.mips));
                g->failed++;
                return Load::Failed;
            }
            scratch_image->truncate(gxm_bytes);
            direct_image = std::move(scratch_image);
            direct_image_linear = false;
        } else {
            direct_image = std::move(scratch_image);
            direct_image_linear = true;
        }
    } else if (t.layout == kLayoutGxmSwizzled) {
        const size_t eb = gfx::format_bytes(f);
        if (direct_gxm) {
            const size_t gxm_bytes =
                gfx::gxm::swizzled_image_bytes(t.stored_width, t.stored_height, std::max(1, int(t.mips)), true, eb);
            if (!gxm_bytes || texels.size() < gxm_bytes) {
                RERROR("texture-subst", "%s: invalid pre-swizzled DXT payload (%zu bytes for %ux%u mips %u)",
                       t.asset_name.c_str(), texels.size(), unsigned(t.stored_width), unsigned(t.stored_height),
                       unsigned(t.mips));
                g->failed++;
                return Load::Failed;
            }
            direct_image = std::make_unique<HeapDeviceImage>(std::move(texels), gxm_bytes);
        } else {
            // Device expects linear block rows (D3D11 / headless / stepped-down mip): restore row order while
            // preserving any trailing PC levels beyond GXM's shorter-side mip limit.
            std::vector<uint8_t> linear;
            if (!gfx::gxm::unswizzled_chain(t.stored_width, t.stored_height, std::max(1, int(t.mips)), true, eb,
                                            texels.data(), texels.size(), linear)) {
                RERROR("texture-subst", "%s: failed to unswizzle DXT payload (%zu bytes for %ux%u mips %u)",
                       t.asset_name.c_str(), texels.size(), unsigned(t.stored_width), unsigned(t.stored_height),
                       unsigned(t.mips));
                g->failed++;
                return Load::Failed;
            }
            texels = std::move(linear);
        }
    } else if (f == gfx::Format::RGBA4) {
        // A device without RGBA 4444 (D3D11) gets each nibble n as n * 17, the value the GPU would read.
        if (needs_cpu_expand) {
            const size_t n = texels.size() / 2;
            std::vector<uint8_t> out(n * 4);
            for (size_t k = 0; k < n; k++) {
                const uint16_t v = uint16_t(texels[2 * k] | texels[2 * k + 1] << 8);
                for (int c = 0; c < 4; c++) out[4 * k + c] = uint8_t(((v >> (4 * c)) & 15) * 17);
            }
            texels = std::move(out);
            f = gfx::Format::RGBA8;
        }
    } else if (gfx::is_paletted(f)) {
        // A device without hardware paletted textures (D3D11 / headless) expands [palette | indices] to RGBA8 on CPU.
        if (needs_cpu_expand) {
            std::vector<uint8_t> out;
            if (!expand_paletted_to_rgba8(f, t.stored_width, t.stored_height, texels.data(), texels.size(), out)) {
                RERROR("texture-subst", "%s: invalid paletted texel payload (%zu bytes for %ux%u format %u)",
                       t.asset_name.c_str(), texels.size(), unsigned(t.stored_width), unsigned(t.stored_height),
                       unsigned(t.format));
                g->failed++;
                return Load::Failed;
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
    if (direct_image) {
        std::vector<uint8_t>().swap(tex.pixels);
        tex.staged_image = std::move(direct_image);
        tex.staged_image_linear = direct_image_linear;
    } else {
        tex.pixels = std::move(texels);
        tex.staged_image.reset();
        tex.staged_image_linear = false;
    }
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

namespace {
// Decodes stored bytes (checked) to the texels, then to the device's memory image when the device has one: what
// load() would do on its frame, done here on the reading thread. False if they don't decode (load() reads them
// again and says why).
bool stage_stored(const Texture& t, std::vector<uint8_t>& stored, State::Ahead& out) {
    const double t0 = platform::now();
    std::vector<uint8_t> texels;
    if (t.codec == kCodecLz4) {
        texels.resize(size_t(t.texel_bytes));
        const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(stored.data()), reinterpret_cast<char*>(texels.data()),
                                          int(stored.size()), int(texels.size()));
        if (n < 0 || uint64_t(n) != t.texel_bytes) return false;
        std::vector<uint8_t>().swap(stored);
    } else {
        texels = std::move(stored);
    }
    out.kind = State::Kind::Texels;
    if (gfx::Device::DeviceImageFn fn = g_image_fn.load()) {
        gfx::TextureDesc d;
        d.width = t.stored_width;
        d.height = t.stored_height;
        d.format = device_format(t.format);
        d.mips = std::max(1, int(t.mips));
        const gfx::Device::DeviceImageInput input =
            t.layout == kLayoutGxmSwizzled ? gfx::Device::DeviceImageInput::GxmSwizzled
                                           : gfx::Device::DeviceImageInput::Linear;
        if (std::unique_ptr<gfx::DeviceImage> image = fn(d, texels.data(), texels.size(), input)) {
            std::vector<uint8_t>().swap(texels);
            out.image = std::move(image);
            out.kind = State::Kind::Image;
        }
    }
    out.bytes = std::move(texels);
    std::lock_guard<platform::Mutex> lk(g->ahead_mu);
    g->stage_ms += (platform::now() - t0) * 1000.0;
    return true;
}

// Whether a texture of `bytes` texels is staged now: big enough to be worth it, within the budget with what is staged
// and being staged, and with the C heap's reserve left besides its decode (the texels; a device image is in memory of
// the device's, gfx::DeviceImage).
enum class Room { Yes, NotNow, Never };
Room stage_room(uint64_t bytes) {
    const size_t budget = stage_budget();
    if (!budget || bytes < kStageMinBytes || bytes > budget) return Room::Never;
    if (g_staged_bytes.load() + bytes > budget) return Room::NotNow;
    const int64_t free_heap = query_c_heap_free_bytes();
    if (free_heap >= 0 && free_heap < kStageHeapReserve + int64_t(bytes)) return Room::NotNow;
    return Room::Yes;
}
}  // namespace

bool prefetch_stored(long index, uint64_t gen, bool* stage_open) {
    if (!g || index < 0 || size_t(index) >= g->manifest.textures.size()) return false;
    {
        std::lock_guard<platform::Mutex> lk(g->ahead_mu);
        if (g->ahead.count(index)) return true;
    }
    const Texture& t = g->manifest.textures[size_t(index)];
    std::vector<uint8_t> stored;
    std::string why;
    if (g->folder.read_at(g->containers[t.container], t.offset, t.stored_size, stored, why) != texture_pack::ReadResult::Ok)
        return false;
    g->container_reads++;
    if (g->verify_stored) {
        uint8_t digest[32];
        sha256(stored.data(), stored.size(), digest);
        g->stored_hashes++;
        if (std::memcmp(digest, t.sha256, 32) != 0) return false;  // load() reads them again and says why
    }
    State::Ahead entry;
    // Staged in list order (first use order): once one has no room, the ones after it wait for stage_held.
    const Room room = stage_open && *stage_open ? stage_room(t.texel_bytes) : Room::Never;
    if (room == Room::NotNow) *stage_open = false;
    if (room == Room::Yes) {
        g_staged_bytes += t.texel_bytes;  // reserved while it is made
        State::Ahead staged;
        const bool ok = stage_stored(t, stored, staged);
        g_staged_bytes -= t.texel_bytes;
        if (!ok) return false;
        entry = std::move(staged);
    } else {
        entry.bytes = std::move(stored);
    }
    std::lock_guard<platform::Mutex> lk(g->ahead_mu);
    if (serialize::prefetch::generation().load() != gen) return false;  // cancelled: drop_prefetched may have run
    const size_t n = entry.size();
    const bool staged = entry.kind != State::Kind::Stored;
    if (g->ahead.emplace(index, std::move(entry)).second) {
        if (staged) {
            g_staged_bytes += n;
            g->staged++;
        } else {
            g_ahead_bytes += n;
        }
    }
    return true;
}

Stage stage_held(long index, uint64_t gen) {
    if (!g || index < 0 || size_t(index) >= g->manifest.textures.size()) return Stage::Skip;
    const Texture& t = g->manifest.textures[size_t(index)];
    std::vector<uint8_t> stored;
    {
        std::lock_guard<platform::Mutex> lk(g->ahead_mu);
        auto it = g->ahead.find(index);
        if (it == g->ahead.end() || it->second.kind != State::Kind::Stored) return Stage::Skip;
        const Room room = stage_room(t.texel_bytes);
        if (room != Room::Yes) return room == Room::Never ? Stage::Skip : Stage::NoRoom;
        if (serialize::prefetch::generation().load() != gen) return Stage::Skip;
        stored = std::move(it->second.bytes);
        it->second.kind = State::Kind::Busy;
        g_ahead_bytes -= stored.size();
        g_staged_bytes += t.texel_bytes;
    }
    State::Ahead staged;
    const bool ok = stage_stored(t, stored, staged);
    std::lock_guard<platform::Mutex> lk(g->ahead_mu);
    g_staged_bytes -= t.texel_bytes;
    auto it = g->ahead.find(index);
    if (it == g->ahead.end() || it->second.kind != State::Kind::Busy) return Stage::Done;  // dropped meanwhile
    if (!ok) {
        g->ahead.erase(it);
        return Stage::Done;
    }
    g_staged_bytes += staged.size();
    g->staged++;
    it->second = std::move(staged);
    return Stage::Done;
}

void use_device(gfx::Device* dev) { g_image_fn.store(dev ? dev->device_image_fn() : nullptr); }

size_t prefetched_bytes() { return g_ahead_bytes.load(); }
size_t staged_bytes() { return g_staged_bytes.load(); }

namespace {
size_t drop_where(const std::unordered_set<long>* keep, bool staged_only) {
    if (!g) return 0;
    std::lock_guard<platform::Mutex> lk(g->ahead_mu);
    size_t n = 0;
    for (auto it = g->ahead.begin(); it != g->ahead.end();) {
        const State::Kind k = it->second.kind;
        if ((keep && keep->count(it->first)) || (staged_only && k == State::Kind::Stored)) {
            ++it;
            continue;
        }
        const size_t b = it->second.size();
        n += b;
        if (k == State::Kind::Stored) {
            g_ahead_bytes -= b;
        } else if (k != State::Kind::Busy) {
            g_staged_bytes -= b;
            g->staged_dropped++;
        }
        it = g->ahead.erase(it);
    }
    return n;
}
}  // namespace

size_t drop_prefetched(const std::unordered_set<long>* keep) { return drop_where(keep, false); }
size_t drop_staged() { return drop_where(nullptr, true); }

size_t try_drop_prefetched_for_oom() noexcept {
    if (g_ahead_bytes.load(std::memory_order_relaxed) == 0 && g_staged_bytes.load(std::memory_order_relaxed) == 0)
        return 0;
    State* s = g_oom_state.load(std::memory_order_acquire);
    if (!s) return 0;
    constexpr size_t kBatch = 32;
    State::Ahead batch[kBatch];
    size_t total_freed = 0;
    for (;;) {
        size_t count = 0;
        bool done = true;
        {
            std::unique_lock<platform::Mutex> lk(s->ahead_mu, std::try_to_lock);
            if (!lk.owns_lock()) break;
            for (auto it = s->ahead.begin(); it != s->ahead.end();) {
                const State::Kind k = it->second.kind;
                if (k == State::Kind::Busy) {
                    ++it;
                    continue;
                }
                if (count >= kBatch) {
                    done = false;
                    break;
                }
                const size_t b = it->second.size();
                total_freed += b;
                if (k == State::Kind::Stored) {
                    g_ahead_bytes -= b;
                } else {
                    g_staged_bytes -= b;
                    s->staged_dropped++;
                }
                batch[count++] = std::move(it->second);
                it = s->ahead.erase(it);
            }
        }
        for (size_t i = 0; i < count; i++) {
            std::vector<uint8_t>().swap(batch[i].bytes);
            batch[i].image.reset();
        }
        if (done || count == 0) break;
    }
    return total_freed;
}

bool expand_paletted_to_rgba8(gfx::Format format, int width, int height, const uint8_t* src, size_t src_size,
                              std::vector<uint8_t>& out) {
    if (!gfx::is_paletted(format) || width <= 0 || height <= 0 || width > 16384 || height > 16384 || !src) return false;
    const size_t pal_bytes = gfx::palette_bytes(format);
    const size_t row_bytes = gfx::row_pitch(format, width);
    const size_t needed = pal_bytes + row_bytes * size_t(height);
    if (src_size < needed) return false;
    const uint8_t* pal = src;
    const uint8_t* idx = src + pal_bytes;
    out.resize(size_t(width) * size_t(height) * 4);
    if (format == gfx::Format::P8) {
        for (int y = 0; y < height; y++) {
            const uint8_t* srow = idx + size_t(y) * row_bytes;
            uint8_t* drow = out.data() + size_t(y) * size_t(width) * 4;
            for (int x = 0; x < width; x++) {
                std::memcpy(drow + size_t(x) * 4, pal + size_t(srow[x]) * 4, 4);
            }
        }
        return true;
    }
    // P4: low nibble (bits 3..0) = even x, high nibble (bits 7..4) = odd x.
    for (int y = 0; y < height; y++) {
        const uint8_t* srow = idx + size_t(y) * row_bytes;
        uint8_t* drow = out.data() + size_t(y) * size_t(width) * 4;
        for (int x = 0; x < width; x++) {
            const uint8_t b = srow[size_t(x >> 1)];
            const uint8_t pi = (x & 1) ? uint8_t(b >> 4) : uint8_t(b & 0x0Fu);
            std::memcpy(drow + size_t(x) * 4, pal + size_t(pi) * 4, 4);
        }
    }
    return true;
}

void log_run_end() {
    if (!g) return;
    if (g->header_generation)
        RLOG("texture-subst", "run: validated %llu texture headers, skipped %llu header reads on upload",
             (unsigned long long)g->headers_validated, (unsigned long long)g->headers_reused);
    if (g->ahead_used) RLOG("texture-subst", "run: %llu textures' stored bytes were read ahead (first-use list)",
                            (unsigned long long)g->ahead_used);
    if (g->staged)
        RLOG("texture-subst", "run: %llu textures staged ahead (decoded%s on the reading thread in %.0f ms), %llu of "
             "them used, %llu dropped unused", (unsigned long long)g->staged,
             g_image_fn.load() ? " and laid out for the device" : "", g->stage_ms, (unsigned long long)g->staged_used,
             (unsigned long long)g->staged_dropped);
    RLOG("texture-subst", "run: %llu textures from the pack (%llu of them readable assets the port approved; %.1f MiB "
         "read, %.1f MiB of texels; %.0f ms reading, %.0f ms SHA-256, %.0f ms decoding), %llu failed (%llu not the "
         "pack's asset), %llu loads of textures it doesn't list; %s, %llu own texels checked in %.0f ms",
         (unsigned long long)g->loaded, (unsigned long long)g->approved, g->stored_bytes / 1048576.0,
         g->texel_bytes / 1048576.0, g->read_ms, g->hash_ms, g->decode_ms, (unsigned long long)g->failed,
         (unsigned long long)g->stale, (unsigned long long)g->not_listed, g->bound ? "bound to the data" : "not bound",
         (unsigned long long)g->checked, g->check_ms);
}

bool verify_stored_enabled() { return g && g->verify_stored; }
uint64_t stored_hashes_for_test() { return g ? g->stored_hashes.load() : 0; }
uint64_t container_reads_for_test() { return g ? g->container_reads.load() : 0; }
int64_t c_heap_free_bytes() { return query_c_heap_free_bytes(); }
void set_c_heap_probe_for_test(int64_t (*probe)()) {
    g_c_heap_probe.store(probe ? probe : &platform::c_heap_free_bytes, std::memory_order_relaxed);
}
bool mark_ahead_busy_for_test(long index, size_t busy_bytes) {
    if (!g) return false;
    std::lock_guard<platform::Mutex> lk(g->ahead_mu);
    auto it = g->ahead.find(index);
    if (it == g->ahead.end() || it->second.kind != State::Kind::Stored) return false;
    const size_t prev = it->second.size();
    std::vector<uint8_t>().swap(it->second.bytes);
    it->second.image.reset();
    it->second.kind = State::Kind::Busy;
    g_ahead_bytes -= prev;
    g_staged_bytes += busy_bytes;
    return true;
}
void clear_ahead_busy_for_test(long index, size_t busy_bytes) {
    if (!g) return;
    std::lock_guard<platform::Mutex> lk(g->ahead_mu);
    auto it = g->ahead.find(index);
    if (it == g->ahead.end() || it->second.kind != State::Kind::Busy) return;
    g->ahead.erase(it);
    g_staged_bytes -= busy_bytes;
}

}  // namespace radical::render::texture_subst
