// Cg to GXP at run time with the console's own compiler, SceShaccCg; see gfx/gxm/gxm.h.
//
// The module is the system's libshacccg.suprx, which homebrew keeps at ur0:data (vitaGL and
// SDL2's GXM renderer use it the same way). It is loaded once; the program's import stubs for
// SceShaccCg are bound when it starts. Compiled programs are cached by a hash of everything
// that went into them, so a second launch reads them instead of compiling.
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/shacccg.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "core/log.h"
#include "core/platform.h"
#include "gfx/gxm/gxm.h"
#include "render/program_source.h"
#include "serialize/io.h"
#include "serialize/pooled_fs.h"

namespace radical::gfx::gxm {

namespace {

const char* const kModulePaths[] = {"ur0:data/libshacccg.suprx", "ur0:data/external/libshacccg.suprx"};

// The cache file's layout version. Raise it when the file layout, the key or the meaning of an
// entry changes; old entries then miss and are compiled again.
constexpr uint32_t kCacheSchema = 2;
constexpr char kCacheMagic[4] = {'R', 'G', 'X', 'C'};

// The compile options, in one place: compile() sets exactly these, and their text is part of
// every cache key and of every program's Cg digest (render/program_source.h, kCgCompileOptions,
// which compile() checks this text against).
constexpr int kUseFx = 1;
constexpr int kOptimizationLevel = 3;
constexpr int kFastmath = 0;  // keep IEEE results where the batcher relies on them
constexpr int kFastprecision = 0;
constexpr int kFastint = 0;
constexpr int kWarningLevel = 1;
const char* const kEntry = "main";

std::string options_text() {
    char t[160];
    std::snprintf(t, sizeof t, "entry=%s fx=%d O%d fastmath=%d fastprecision=%d fastint=%d W%d locale=en", kEntry, kUseFx,
                  kOptimizationLevel, kFastmath, kFastprecision, kFastint, kWarningLevel);
    return t;
}

std::mutex g_mutex;
int g_state = 0;  // 0 not tried, 1 loaded, -1 missing
std::string g_why;
std::string g_cache_dir = "ux0:data/radical/shader-cache";
bool g_identity_known = false;
std::string g_identity;  // the installed compiler module: path, size and time; "" if none

void* compiler_malloc(unsigned int n) { return std::malloc(n); }

uint64_t fnv1a(uint64_t h, const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
constexpr uint64_t kFnvBasis = 1469598103934665603ull;

void make_dirs(const std::string& path) {
    for (size_t i = 0; i < path.size(); i++)
        if (path[i] == '/') sceIoMkdir(path.substr(0, i).c_str(), 0777);
    sceIoMkdir(path.c_str(), 0777);
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    SceUID fd = serialize::vita_open(path.c_str(), SCE_O_RDONLY, 0, false);
    if (fd < 0) return false;
    SceOff size = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    bool ok = size > 0 && size < (16 << 20);
    if (ok) {
        out.resize(size_t(size));
        ok = sceIoRead(fd, out.data(), SceSize(size)) == int(size);
    }
    sceIoClose(fd);
    return ok;
}

bool write_file(const std::string& path, const std::vector<uint8_t>& data) {
    std::string tmp = path + ".tmp";
    SceUID fd = serialize::vita_open(tmp.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666, false);
    if (fd < 0) return false;
    bool ok = sceIoWrite(fd, data.data(), SceSize(data.size())) == int(data.size());
    sceIoClose(fd);
    if (!ok) {
        sceIoRemove(tmp.c_str());
        return false;
    }
    sceIoRemove(path.c_str());
    return sceIoRename(tmp.c_str(), path.c_str()) >= 0;
}

// The installed compiler, without loading it: the module file's path, size and modification
// time. Cheap enough for every cache read, and it changes when the module is replaced.
std::string compiler_identity() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_identity_known) {
        g_identity_known = true;
        for (const char* path : kModulePaths) {
            SceIoStat st;
            if (sceIoGetstat(path, &st) < 0) continue;
            char t[192];
            std::snprintf(t, sizeof t, "%s size=%lld mtime=%04u-%02u-%02u %02u:%02u:%02u.%06u", path, (long long)st.st_size,
                          unsigned(st.st_mtime.year), unsigned(st.st_mtime.month), unsigned(st.st_mtime.day),
                          unsigned(st.st_mtime.hour), unsigned(st.st_mtime.minute), unsigned(st.st_mtime.second),
                          unsigned(st.st_mtime.microsecond));
            g_identity = t;
            break;
        }
    }
    return g_identity;
}

uint64_t cache_key(Stage stage, const std::string& source, const std::vector<std::string>& defines) {
    uint64_t h = kFnvBasis;
    h = fnv1a(h, &kCacheSchema, sizeof kCacheSchema);
    const std::string opts = options_text();
    h = fnv1a(h, opts.c_str(), opts.size() + 1);
    const char* profile = stage == Stage::Vertex ? "sce_vp_psp2" : "sce_fp_psp2";
    h = fnv1a(h, profile, std::strlen(profile) + 1);
    const uint32_t n = uint32_t(source.size());
    h = fnv1a(h, &n, sizeof n);
    h = fnv1a(h, source.data(), source.size());
    for (const std::string& d : defines) h = fnv1a(h, d.c_str(), d.size() + 1);
    return h;
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
}
void put64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; i++) v.push_back(uint8_t(x >> (8 * i)));
}
uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t get64(const uint8_t* p) { return uint64_t(get32(p)) | uint64_t(get32(p + 4)) << 32; }

std::vector<uint8_t> wrap_entry(uint64_t key, const std::string& identity, const std::vector<uint8_t>& gxp) {
    std::vector<uint8_t> f(kCacheMagic, kCacheMagic + 4);
    put32(f, kCacheSchema);
    put64(f, key);
    put32(f, uint32_t(identity.size()));
    f.insert(f.end(), identity.begin(), identity.end());
    put32(f, uint32_t(gxp.size()));
    put64(f, fnv1a(kFnvBasis, gxp.data(), gxp.size()));
    f.insert(f.end(), gxp.begin(), gxp.end());
    return f;
}

// A cache file's GXP, or false with the reason it can't be used.
bool unwrap_entry(const std::vector<uint8_t>& f, uint64_t key, const std::string& identity, std::vector<uint8_t>& gxp,
                  std::string& why) {
    if (f.size() < 20 || std::memcmp(f.data(), kCacheMagic, 4) != 0) return why = "not a cache entry", false;
    if (get32(&f[4]) != kCacheSchema) return why = "an older cache schema", false;
    if (get64(&f[8]) != key) return why = "another program's key", false;
    const size_t id_len = get32(&f[16]);
    if (id_len > 1024 || f.size() < 20 + id_len + 12) return why = "truncated header", false;
    const std::string made_by(reinterpret_cast<const char*>(&f[20]), id_len);
    const size_t at = 20 + id_len;
    const size_t n = get32(&f[at]);
    const uint64_t sum = get64(&f[at + 4]);
    if (f.size() != at + 12 + n) return why = "truncated or padded GXP", false;
    if (fnv1a(kFnvBasis, &f[at + 12], n) != sum) return why = "checksum mismatch", false;
    // With no compiler installed, any compiler's output is better than none.
    if (!identity.empty() && made_by != identity) return why = "made by another compiler (" + made_by + ")", false;
    gxp.assign(f.begin() + ptrdiff_t(at + 12), f.end());
    if (!validate_gxp(gxp.data(), gxp.size(), &why)) {
        gxp.clear();
        return false;
    }
    return true;
}

// The compiler reads its one source through this callback.
SceShaccCgSourceFile g_source;
SceShaccCgSourceFile* open_source(const char* name, const SceShaccCgSourceLocation*, const SceShaccCgCompileOptions*,
                                  const char** error) {
    if (std::strcmp(name, g_source.fileName) == 0) return &g_source;
    if (error) *error = "only the program's own source can be opened";
    return nullptr;
}

std::string cache_file(uint64_t key) {
    char name[64];
    std::snprintf(name, sizeof name, "/%016llx.gxp", (unsigned long long)key);
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_cache_dir + name;
}

}  // namespace

bool validate_gxp(const uint8_t* d, size_t n, std::string* why) {
    // The layout is SceGxmProgram's as Vita3K reads it (vita3k/gxm/include/gxm/types.h): every
    // offset is in bytes from its own field. 156 bytes of header.
    constexpr size_t kHeader = 156;
    char msg[128];
    auto fail = [&](const char* m) {
        if (why) *why = m;
        return false;
    };
    if (!d || n < kHeader) return fail("shorter than a GXP header");
    if (std::memcmp(d, "GXP\0", 4) != 0) return fail("no GXP magic");
    auto at = [&](size_t off) { return get32(d + off); };
    const size_t size = at(8);
    if (size < kHeader || size > n) {
        // (newlib's printf has no %zu: see core/log.cpp)
        std::snprintf(msg, sizeof msg, "the header says %u bytes, the blob has %u", unsigned(size), unsigned(n));
        return fail(msg);
    }
    // A table of `count` elements of `elem` bytes at the offset stored in `field`.
    auto table = [&](size_t field, uint32_t count, size_t elem, const char* what, uint64_t* start_out = nullptr) {
        if (count == 0) return true;
        const uint64_t start = uint64_t(field) + at(field);
        if (count > 65536 || start < kHeader || start + uint64_t(count) * elem > size) {
            std::snprintf(msg, sizeof msg, "%s (%u x %u bytes at %llu) outside the %u-byte program", what, unsigned(count),
                          unsigned(elem), (unsigned long long)start, unsigned(size));
            return fail(msg);
        }
        if (start_out) *start_out = start;
        return true;
    };
    uint64_t params = 0;
    const uint32_t param_count = at(36);
    if (!table(40, param_count, 16, "the parameter table", &params)) return false;
    for (uint32_t i = 0; i < param_count; i++) {
        const uint64_t p = params + uint64_t(i) * 16;
        const int64_t name = int64_t(p) + int32_t(at(size_t(p)));
        if (name < int64_t(kHeader) || uint64_t(name) >= size || !std::memchr(d + name, 0, size - size_t(name))) {
            std::snprintf(msg, sizeof msg, "parameter %u's name is outside the program", i);
            return fail(msg);
        }
    }
    if (at(44) && !table(44, 1, 32, "the varyings")) return false;
    if (!table(64, at(60), 8, "the primary program")) return false;
    if (!table(72, at(68), 8, "the secondary program")) return false;
    if (!table(116, at(112), 8, "the literals")) return false;
    if (!table(124, at(120), 8, "the uniform buffers")) return false;
    if (!table(132, at(128), 4, "the dependent samplers")) return false;
    if (!table(140, at(136), 4, "the texture-buffer samplers")) return false;
    if (!table(148, at(144), 8, "the parameter containers")) return false;
    return true;
}

bool compiler_available(std::string* why) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_state == 0) {
        g_state = -1;
        for (const char* path : kModulePaths) {
            SceIoStat st;
            if (sceIoGetstat(path, &st) < 0) continue;
            int status = 0;
            SceUID m = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, &status);
            // Out of descriptors (0x80010018, EMFILE): the loader's pool gives idle ones back.
            for (int i = 0; i < 8 && m == SceUID(0x80010018) && serialize::shed_descriptor(); i++)
                m = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, &status);
            if (m < 0) {
                g_why = std::string("loading ") + path + " failed";
                char code[16];
                std::snprintf(code, sizeof code, " (0x%08x)", unsigned(m));
                g_why += code;
                continue;
            }
            sceShaccCgSetDefaultAllocator(compiler_malloc, std::free);
            g_state = 1;
            const char* v = sceShaccCgGetVersionString();
            RLOG("shacccg", "SceShaccCg loaded from %s (version %s)", path, v ? v : "?");
            break;
        }
        if (g_state < 0 && g_why.empty())
            g_why = "no libshacccg.suprx in ur0:data (the console's Cg compiler, as vitaGL needs it)";
        if (g_state < 0) RWARN("shacccg", "%s: GXP programs can only come from the cache", g_why.c_str());
    }
    if (why) *why = g_why;
    return g_state > 0;
}

void set_cache_dir(const std::string& dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cache_dir = dir;
}

std::string cache_path(Stage stage, const std::string& source, const std::vector<std::string>& defines) {
    return cache_file(cache_key(stage, source, defines));
}

bool compile(Stage stage, const std::string& source, const std::vector<std::string>& defines, CompileResult& out,
             bool recompile) {
    const double t0 = platform::now();
    out = CompileResult();
    // A program's Cg digest (what a texture pack's declarations name) includes these options:
    // compiling with others would run a program the digest doesn't describe.
    if (options_text() != render::kCgCompileOptions) {
        out.log = "the compile options (" + options_text() + ") aren't render::kCgCompileOptions";
        return false;
    }
    const uint64_t key = cache_key(stage, source, defines);
    const std::string path = cache_file(key);
    const std::string identity = compiler_identity();
    std::vector<uint8_t> file;
    if (recompile) {
        if (sceIoRemove(path.c_str()) >= 0) RLOG("shacccg", "%s: dropped from the cache, compiling again", path.c_str());
    } else if (read_file(path, file)) {
        std::string why;
        if (unwrap_entry(file, key, identity, out.gxp, why)) {
            out.from_cache = true;
            out.seconds = platform::now() - t0;
            return true;
        }
        RWARN("shacccg", "%s: %s; deleted, compiling again", path.c_str(), why.c_str());
        sceIoRemove(path.c_str());
    }
    out.gxp.clear();
    std::string why;
    if (!compiler_available(&why)) {
        out.log = why;
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);  // the compiler isn't known to be reentrant
    g_source.fileName = "<radical>";
    g_source.text = source.c_str();
    g_source.size = SceUInt32(source.size());
    SceShaccCgCompileOptions opt;
    sceShaccCgInitializeCompileOptions(&opt);
    opt.mainSourceFile = g_source.fileName;
    opt.targetProfile = stage == Stage::Vertex ? SCE_SHACCCG_PROFILE_VP : SCE_SHACCCG_PROFILE_FP;
    opt.entryFunctionName = kEntry;
    std::vector<const char*> defs;
    for (const std::string& d : defines) defs.push_back(d.c_str());
    opt.macroDefinitionCount = SceUInt32(defs.size());
    opt.macroDefinitions = defs.empty() ? nullptr : defs.data();
    opt.locale = SCE_SHACCCG_ENGLISH;
    opt.useFx = kUseFx;
    opt.optimizationLevel = kOptimizationLevel;
    opt.useFastmath = kFastmath;
    opt.useFastprecision = kFastprecision;
    opt.useFastint = kFastint;
    opt.warningLevel = kWarningLevel;
    SceShaccCgCallbackList cb;
    sceShaccCgInitializeCallbackList(&cb, SCE_SHACCCG_TRIVIAL);
    cb.openFile = open_source;
    const SceShaccCgCompileOutput* r = sceShaccCgCompileProgram(&opt, &cb, 0);
    if (!r) {
        out.log = "sceShaccCgCompileProgram returned nothing";
        return false;
    }
    for (int i = 0; i < r->diagnosticCount; i++) {
        const SceShaccCgDiagnosticMessage& d = r->diagnostics[i];
        char line[32] = "";
        if (d.location) std::snprintf(line, sizeof line, "line %u: ", unsigned(d.location->lineNumber));
        out.log += std::string(d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_ERROR ? "error: " : d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_WARNING ? "warning: " : "") +
                   line + (d.message ? d.message : "") + "\n";
    }
    bool ok = r->programData && r->programSize > 0;
    if (ok) out.gxp.assign(r->programData, r->programData + r->programSize);
    sceShaccCgDestroyCompileOutput(r);
    out.seconds = platform::now() - t0;
    if (!ok) return false;
    std::string bad;
    if (!validate_gxp(out.gxp.data(), out.gxp.size(), &bad)) {
        out.log += "the compiler's output fails the GXP check: " + bad;
        out.gxp.clear();
        return false;
    }
    make_dirs(g_cache_dir);
    if (!write_file(path, wrap_entry(key, identity, out.gxp))) RWARN("shacccg", "could not write %s", path.c_str());
    return true;
}

}  // namespace radical::gfx::gxm
