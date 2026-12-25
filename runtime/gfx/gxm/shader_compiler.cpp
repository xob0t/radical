// Cg to GXP at run time with the console's own compiler, SceShaccCg; see gfx/gxm/gxm.h.
//
// Pre-compiled GXP blobs shipped in the VPK (app0:shader-cache, built ahead of time on Vita3K) are
// checked first so normal boots need zero runtime compiles and never load libshacccg.suprx. Any
// miss falls back to the writable runtime cache (ux0:data), and only an uncached miss loads
// ur0:data/libshacccg.suprx and compiles with SceShaccCg.
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/shacccg.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "core/log.h"
#include "core/mutex.h"
#include "core/native_thread.h"
#include "core/platform.h"
#include "gfx/gxm/gxm.h"
#include "gfx/gxm/compiler_worker.h"
#include "render/program_source.h"
#include "serialize/io.h"
#include "serialize/pooled_fs.h"

namespace radical::gfx::gxm {

namespace {

const char* const kModulePaths[] = {"ur0:data/libshacccg.suprx", "ur0:data/external/libshacccg.suprx"};

platform::Mutex g_mutex;
platform::Mutex g_pack_io_mutex;  // serializes g_pack_fd I/O; lock order: g_pack_io_mutex -> g_mutex
int g_state = 0;  // 0 not tried, 1 loaded, -1 missing
std::string g_why;
std::string g_cache_dir = "ux0:data/radical/shader-cache";
std::string g_precompiled_dir;
bool g_precompiled_is_pack = false;
bool g_precompiled_loaded = false;
uint64_t g_precompiled_gen = 0;
std::vector<CachePackEntry> g_pack_index;
std::vector<uint8_t> g_pack_bytes;
bool g_pack_streaming = false;
uint64_t g_pack_file_size = 0;
SceUID g_pack_fd = -1;
bool g_identity_known = false;
std::string g_identity;  // the installed compiler module: path, size and time; "" if none
ShaderCacheStats g_stats;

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
    std::lock_guard<platform::Mutex> lock(g_mutex);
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

// openFile has no user-data pointer. Each synchronous compile reads its own thread's source.
thread_local SceShaccCgSourceFile g_source;
SceShaccCgSourceFile* open_source(const char* name, const SceShaccCgSourceLocation*, const SceShaccCgCompileOptions*,
                                  const char** error) {
    if (std::strcmp(name, g_source.fileName) == 0) return &g_source;
    if (error) *error = "only the program's own source can be opened";
    return nullptr;
}

std::string join_cache_file(const std::string& dir, uint64_t key) {
    if (dir.empty()) return std::string();
    const char sep = (dir.back() == '/' || dir.back() == ':') ? '\0' : '/';
    return sep ? (dir + "/" + cache_filename(key)) : (dir + cache_filename(key));
}

bool pread_all(SceUID fd, void* dst, size_t len, SceOff off) {
    constexpr size_t kMaxChunk = 1u << 20;
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        const size_t chunk = std::min(len - done, kMaxChunk);
        const int got = sceIoPread(fd, p + done, SceSize(chunk), off + SceOff(done));
        if (got <= 0 || size_t(got) > chunk) return false;
        done += size_t(got);
    }
    return true;
}

void ensure_precompiled_pack_loaded(const std::string& path, uint64_t gen) {
    // Keep small packs (<= 1 MiB) resident in RAM; stream larger packs (e.g. 15+ MiB)
    // by keeping only the sorted index (~16 B/entry) and preading individual hits on demand.
    constexpr SceOff kResidentPackLimit = 1 << 20;
    std::vector<uint8_t> whole;
    std::vector<CachePackEntry> idx;
    std::string why;
    bool ok = false;
    bool streaming = false;
    uint64_t total_size = 0;
    SceUID fd = serialize::vita_open(path.c_str(), SCE_O_RDONLY, 0, false);
    if (fd < 0) {
        why = "sceIoOpen failed (" + std::to_string(int(fd)) + ")";
    } else {
        const SceOff size = sceIoLseek(fd, 0, SCE_SEEK_END);
        if (size >= 12 && uint64_t(size) <= uint64_t(UINT32_MAX)) {
            total_size = uint64_t(size);
            if (size <= kResidentPackLimit) {
                whole.resize(size_t(size));
                if (pread_all(fd, whole.data(), whole.size(), 0)) {
                    ok = parse_cache_pack_index(whole.data(), whole.size(), whole.size(), idx, why);
                } else {
                    why = "short read of RGXP pack";
                }
            } else {
                uint8_t hdr[12];
                size_t index_end = 0;
                if (!pread_all(fd, hdr, sizeof hdr, 0)) {
                    why = "short read of RGXP header";
                } else if (parse_cache_pack_header(hdr, sizeof hdr, total_size, index_end, why)) {
                    std::vector<uint8_t> ibuf(index_end);
                    if (pread_all(fd, ibuf.data(), ibuf.size(), 0)) {
                        ok = parse_cache_pack_index(ibuf.data(), ibuf.size(), size_t(total_size), idx, why);
                        // Don't hold an open FD forever for an empty >1 MiB pack.
                        streaming = ok && !idx.empty();
                    } else {
                        why = "short read of RGXP index";
                    }
                }
            }
        } else {
            why = "invalid RGXP file size";
        }
        if (!streaming) {
            sceIoClose(fd);
            fd = -1;
        }
    }
    {
        std::lock_guard<platform::Mutex> io_lock(g_pack_io_mutex);
        std::lock_guard<platform::Mutex> lock(g_mutex);
        if (!g_precompiled_loaded && g_precompiled_is_pack && g_precompiled_gen == gen) {
            if (ok) {
                g_pack_index = std::move(idx);
                g_pack_bytes = std::move(whole);
                g_pack_streaming = streaming;
                g_pack_file_size = total_size;
                if (streaming && fd >= 0) {
                    g_pack_fd = fd;
                    fd = -1;
                    serialize::external_descriptor_opened();
                }
                g_precompiled_loaded = true;
                RLOG("shacccg", "loaded pre-compiled shader pack %s: %u entries (%.2f MiB, %s)", path.c_str(),
                     unsigned(g_pack_index.size()), double(total_size) / 1048576.0,
                     streaming ? "streamed" : "resident");
            } else {
                g_precompiled_loaded = true;
                RWARN("shacccg", "failed to load pre-compiled shader pack %s%s%s", path.c_str(),
                      why.empty() ? "" : ": ", why.c_str());
            }
        }
    }
    if (fd >= 0) sceIoClose(fd);
}

bool read_precompiled_entry(uint64_t key, std::vector<uint8_t>& out, std::string& label_out) {
    constexpr uint32_t kMaxEntryBytes = 16u << 20;
    std::string path;
    bool is_pack = false;
    bool need_load = false;
    uint64_t gen = 0;
    {
        std::lock_guard<platform::Mutex> lock(g_mutex);
        path = g_precompiled_dir;
        is_pack = g_precompiled_is_pack;
        need_load = is_pack && !g_precompiled_loaded;
        gen = g_precompiled_gen;
    }
    if (path.empty()) return false;
    if (!is_pack) {
        label_out = join_cache_file(path, key);
        return read_file(label_out, out);
    }
    if (need_load) ensure_precompiled_pack_loaded(path, gen);
    uint32_t entry_off = 0;
    uint32_t entry_sz = 0;
    {
        std::lock_guard<platform::Mutex> lock(g_mutex);
        if (!g_precompiled_is_pack || g_precompiled_gen != gen) return false;
        const CachePackEntry* e = find_in_cache_pack(g_pack_index, key);
        if (!e) return false;
        if (!g_pack_streaming) {
            if (uint64_t(e->offset) + e->size > g_pack_bytes.size()) return false;
            out.assign(g_pack_bytes.begin() + ptrdiff_t(e->offset),
                       g_pack_bytes.begin() + ptrdiff_t(e->offset + e->size));
            label_out = path + ":" + cache_filename(key);
            return true;
        }
        if (e->size >= kMaxEntryBytes || uint64_t(e->offset) + e->size > g_pack_file_size) return false;
        entry_off = e->offset;
        entry_sz = e->size;
    }
    {
        std::lock_guard<platform::Mutex> io_lock(g_pack_io_mutex);
        {
            std::lock_guard<platform::Mutex> lock(g_mutex);
            if (!g_precompiled_is_pack || g_precompiled_gen != gen || !g_pack_streaming) return false;
        }
        if (g_pack_fd < 0) {
            const int opened = serialize::vita_open(path.c_str(), SCE_O_RDONLY, 0, true);
            if (opened < 0) return false;
            g_pack_fd = SceUID(opened);
        }
        out.resize(entry_sz);
        if (!pread_all(g_pack_fd, out.data(), entry_sz, SceOff(entry_off))) {
            // Descriptor may have been invalidated (e.g. after suspend); close, reopen once, and retry.
            sceIoClose(g_pack_fd);
            g_pack_fd = -1;
            serialize::external_descriptor_closed();
            const int reopened = serialize::vita_open(path.c_str(), SCE_O_RDONLY, 0, true);
            if (reopened >= 0) g_pack_fd = SceUID(reopened);
            if (g_pack_fd < 0 || !pread_all(g_pack_fd, out.data(), entry_sz, SceOff(entry_off))) {
                out.clear();
                return false;
            }
        }
    }
    label_out = path + ":" + cache_filename(key);
    return true;
}

// A missing entry is normal for on-demand compilation. A rejected entry carries the validation reason.
bool read_precompiled_gxp(uint64_t key, std::vector<uint8_t>& gxp, std::string& why) {
    std::vector<uint8_t> file;
    std::string label;
    if (!read_precompiled_entry(key, file, label)) return false;
    if (!unwrap_entry(file, key, {}, /*check_identity=*/false, gxp, why)) {
        why = label + ": " + why;
        return false;
    }
    std::lock_guard<platform::Mutex> lock(g_mutex);
    ++g_stats.precompiled_hits;
    return true;
}

std::string cache_file(uint64_t key) {
    std::lock_guard<platform::Mutex> lock(g_mutex);
    return join_cache_file(g_cache_dir, key);
}

}  // namespace

bool compiler_loaded() {
    std::lock_guard<platform::Mutex> lock(g_mutex);
    return g_state > 0;
}

bool compiler_available(std::string* why) {
    std::lock_guard<platform::Mutex> lock(g_mutex);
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
            sceShaccCgSetDefaultAllocator(CompilerScratch::allocate, CompilerScratch::release);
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
    std::lock_guard<platform::Mutex> lock(g_mutex);
    g_cache_dir = dir;
}

void set_precompiled_cache_dir(const std::string& dir) {
    std::lock_guard<platform::Mutex> io_lock(g_pack_io_mutex);
    SceUID old_fd = -1;
    {
        std::lock_guard<platform::Mutex> lock(g_mutex);
        old_fd = g_pack_fd;
        g_pack_fd = -1;
        g_precompiled_dir = dir;
        g_precompiled_is_pack = dir.size() >= 4 && dir.compare(dir.size() - 4, 4, ".bin") == 0;
        g_precompiled_loaded = false;
        ++g_precompiled_gen;
        g_pack_streaming = false;
        g_pack_file_size = 0;
        g_pack_index.clear();
        std::vector<uint8_t>().swap(g_pack_bytes);
    }
    if (old_fd >= 0) {
        sceIoClose(old_fd);
        serialize::external_descriptor_closed();
    }
}

ShaderCacheStats shader_cache_stats() {
    std::lock_guard<platform::Mutex> lock(g_mutex);
    ShaderCacheStats s = g_stats;
    s.compiler_loaded = g_state > 0;
    return s;
}

bool load_precompiled(const CgCompileJob& job, std::vector<uint8_t>& gxp) {
    std::string why;
    if (compile_options_text() != render::kCgCompileOptions)
        why = "incompatible compiler options";
    else if (read_precompiled_gxp(job.key, gxp, why))
        return true;
    RWARN("shacccg", "%s: optional precompiled %s unavailable (%s)", job.label.c_str(), cache_filename(job.key).c_str(),
          why.empty() ? "missing or unreadable" : why.c_str());
    return false;
}

bool has_precompiled_entry(Stage stage, const std::string& source, const std::vector<std::string>& defines) {
    if (compile_options_text() != render::kCgCompileOptions) return false;
    const uint64_t key = cache_key(stage, source, defines);
    std::string path;
    bool is_pack = false;
    bool need_load = false;
    uint64_t gen = 0;
    {
        std::lock_guard<platform::Mutex> lock(g_mutex);
        path = g_precompiled_dir;
        is_pack = g_precompiled_is_pack;
        need_load = is_pack && !g_precompiled_loaded;
        gen = g_precompiled_gen;
    }
    if (path.empty()) return false;
    if (!is_pack) {
        const std::string f = join_cache_file(path, key);
        SceIoStat st;
        return !f.empty() && sceIoGetstat(f.c_str(), &st) >= 0 && st.st_size > 0;
    }
    if (need_load) ensure_precompiled_pack_loaded(path, gen);
    std::lock_guard<platform::Mutex> lock(g_mutex);
    if (!g_precompiled_is_pack || g_precompiled_gen != gen) return false;
    const CachePackEntry* e = find_in_cache_pack(g_pack_index, key);
    const uint64_t limit = g_pack_streaming ? g_pack_file_size : uint64_t(g_pack_bytes.size());
    return e && uint64_t(e->offset) + e->size <= limit;
}

std::string cache_path(Stage stage, const std::string& source, const std::vector<std::string>& defines) {
    return cache_file(cache_key(stage, source, defines));
}

// The compiler on `source`, with the given fastmath and fastprecision; no cache. The caller has loaded it.
bool run_compiler(Stage stage, const std::string& source, const std::vector<std::string>& defines, int fastmath,
                  int fastprecision, CompileResult& out) {
    g_source.fileName = "<radical>";
    g_source.text = source.c_str();
    g_source.size = SceUInt32(source.size());
    SceShaccCgCompileOptions opt;
    sceShaccCgInitializeCompileOptions(&opt);
    opt.mainSourceFile = g_source.fileName;
    opt.targetProfile = stage == Stage::Vertex ? SCE_SHACCCG_PROFILE_VP : SCE_SHACCCG_PROFILE_FP;
    opt.entryFunctionName = kCompileEntry;
    std::vector<const char*> defs;
    for (const std::string& d : defines) defs.push_back(d.c_str());
    opt.macroDefinitionCount = SceUInt32(defs.size());
    opt.macroDefinitions = defs.empty() ? nullptr : defs.data();
    opt.locale = SCE_SHACCCG_ENGLISH;
    opt.useFx = kCompileUseFx;
    opt.optimizationLevel = kCompileOptimizationLevel;
    opt.useFastmath = fastmath;
    opt.useFastprecision = fastprecision;
    opt.useFastint = kCompileFastint;
    opt.warningLevel = kCompileWarningLevel;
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
        out.log += std::string(d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_ERROR ? "error: "
                               : d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_WARNING ? "warning: "
                                                                                 : "") +
                   line + (d.message ? d.message : "") + "\n";
    }
    bool ok = r->programData && r->programSize > 0;
    if (ok) out.gxp.assign(r->programData, r->programData + r->programSize);
    sceShaccCgDestroyCompileOutput(r);
    if (!ok) return false;
    std::string bad;
    if (!validate_gxp(out.gxp.data(), out.gxp.size(), &bad)) {
        out.log += "the compiler's output fails the GXP check: " + bad;
        out.gxp.clear();
        return false;
    }
    return true;
}

bool compile(Stage stage, const std::string& source, const std::vector<std::string>& defines, CompileResult& out,
             bool recompile) {
    const double t0 = platform::now();
    out = CompileResult();
    // A program's Cg digest (what a texture pack's declarations name) includes these options:
    // compiling with others would run a program the digest doesn't describe.
    const std::string opts = compile_options_text();
    if (opts != render::kCgCompileOptions) {
        out.log = "the compile options (" + opts + ") aren't render::kCgCompileOptions";
        return false;
    }
    const uint64_t key = cache_key(stage, source, defines);
    const std::string path = cache_file(key);
    std::vector<uint8_t> file;
    if (recompile) {
        if (sceIoRemove(path.c_str()) >= 0) RLOG("shacccg", "%s: dropped from the cache, compiling again", path.c_str());
    } else {
        // 1. Pre-compiled cache shipped in the VPK (read-only pack or folder): no local compiler stat or load needed.
        std::string pre_error;
        if (read_precompiled_gxp(key, out.gxp, pre_error)) {
            out.from_cache = true;
            out.from_precompiled = true;
            out.seconds = platform::now() - t0;
            return true;
        }
        if (!pre_error.empty()) RWARN("shacccg", "pre-compiled entry rejected (%s); falling back", pre_error.c_str());
        // 2. Writable runtime cache on ux0:.
        if (read_file(path, file)) {
            const std::string identity = compiler_identity();
            std::string why;
            if (unwrap_entry(file, key, identity, /*check_identity=*/true, out.gxp, why)) {
                {
                    std::lock_guard<platform::Mutex> lock(g_mutex);
                    g_stats.runtime_cache_hits++;
                }
                out.from_cache = true;
                out.seconds = platform::now() - t0;
                return true;
            }
            RWARN("shacccg", "%s: %s; deleted, compiling again", path.c_str(), why.c_str());
            sceIoRemove(path.c_str());
        }
    }
    {
        std::lock_guard<platform::Mutex> lock(g_mutex);
        g_stats.misses++;
    }
    out.gxp.clear();
    std::string why;
    if (!compiler_available(&why)) {
        out.log = why;
        return false;
    }
    const std::string identity = compiler_identity();
    if (!run_compiler(stage, source, defines, kCompileFastmath, kCompileFastprecision, out)) return false;
    out.seconds = platform::now() - t0;
    std::lock_guard<platform::Mutex> lock(g_mutex);
    g_stats.runtime_compiles++;
    make_dirs(g_cache_dir);
    if (!write_file(path, wrap_entry(key, identity, out.gxp)))
        RWARN("shacccg", "could not write %s", path.c_str());
    return true;
}

// Look up legacy per-key files and the two clear programs created during display
// startup. One directory scan avoids an open for every absent key on the memory card.
static void restore_loose_shaders(const std::vector<CgCompileJob>& jobs, std::vector<LaunchGroup>& groups,
                                  const std::string& identity) {
    SceUID dir = sceIoDopen(g_cache_dir.c_str());
    if (dir < 0) return;
    std::unordered_set<std::string> names;
    SceIoDirent ent{};
    while (sceIoDread(dir, &ent) > 0) names.emplace(ent.d_name);
    sceIoDclose(dir);
    std::vector<uint8_t> file;
    std::string why;
    for (auto& group : groups) {
        if (!group.gxp.empty()) continue;
        for (unsigned i : group.jobs) {
            const auto key = jobs[i].key;
            if (names.count(cache_filename(key)) && read_file(cache_file(key), file) &&
                unwrap_entry(file, key, identity, true, group.gxp, why)) break;
        }
    }
}

bool prepare_shaders(const std::string& jobs_path, const std::string& pack_path,
                     const std::function<bool(unsigned, unsigned)>& progress, std::string& why) {
    const double start = platform::now();
    std::vector<CgCompileJob> jobs;
    {
        std::vector<uint8_t> raw;
        if (!read_file(jobs_path, raw) || !decode_cg_jobs(raw.data(), raw.size(), jobs, why) || jobs.empty())
            return why = "Cannot read the shader list. Reinstall the game. " + why, false;
    }
    for (const auto& j : jobs)
        if (j.key != cache_key(j.stage, j.source, j.defines))
            return why = "Shader list does not match this build. Reinstall the game.", false;

    std::vector<uint64_t> keys;
    keys.reserve(jobs.size());
    for (const auto& j : jobs) keys.push_back(j.key);
    std::sort(keys.begin(), keys.end());
    if (std::adjacent_find(keys.begin(), keys.end()) != keys.end())
        return why = "Duplicate shader job. Reinstall the game.", false;
    const std::string identity = compiler_identity();
    std::vector<uint8_t> pack;
    std::string reason;
    if (read_file(pack_path, pack) && valid_launch_pack(jobs, pack, identity, reason)) {
        RLOG("shacccg", "first launch: verified %u shaders in %.2f s", unsigned(jobs.size()), platform::now() - start);
    } else {
        if (!reason.empty()) RLOG("shacccg", "rebuilding shader pack: %s", reason.c_str());
        const unsigned total = unsigned(jobs.size());
        if (!progress(0, total)) return why = "Could not start the shader display.", false;
        if (compile_options_text() != render::kCgCompileOptions)
            return why = "Shader compiler options do not match this build.", false;
        auto groups = group_launch_jobs(jobs);
        const std::string checkpoint = pack_path + ".partial";
        const double read_start = platform::now();
        // Reuse intact members of an outdated pack, then the last checkpoint. A power
        // loss between remove and rename can leave only the temporary file.
        restore_launch_groups(jobs, groups, pack, identity);
        if (read_file(checkpoint, pack) || read_file(checkpoint + ".tmp", pack))
            restore_launch_groups(jobs, groups, pack, identity);
        pack.clear();
        make_dirs(g_cache_dir);
        restore_loose_shaders(jobs, groups, identity);
        const double read_seconds = platform::now() - read_start;

        // Checkpoints need just one validated entry per group. Seed them with every
        // recovered group so interrupting a resume cannot discard earlier progress.
        using Entry = std::pair<uint64_t, std::vector<uint8_t>>;
        std::vector<Entry> saved;
        std::vector<Entry> entries(total);
        for (const auto& group : groups) {
            if (group.gxp.empty()) continue;
            const auto key = jobs[group.jobs.front()].key;
            saved.emplace_back(key, wrap_entry(key, identity, group.gxp));
        }
        const unsigned reused = unsigned(saved.size());
        constexpr unsigned checkpoint_interval = 24;
        unsigned compiled = 0;
        double compiler_seconds = 0, write_seconds = 0;
        platform::Mutex save_mutex;
        auto save_checkpoint = [&] {
            const auto bytes = encode_cache_pack(saved);
            const double t = platform::now();
            const bool ok = write_file(checkpoint, bytes);
            write_seconds += platform::now() - t;
            return ok;
        };
        // Workers own disjoint groups and result slots. Only the first failure writes
        // why. Join all workers before reading it or publishing the completed pack.
        std::atomic<unsigned> next{0}, done{0};
        std::atomic<bool> stopped{false};
        auto compile_jobs = [&](bool inline_run) {
            while (!stopped.load()) {
                const unsigned index = next.fetch_add(1);
                if (index >= groups.size()) return;
                auto& group = groups[index];
                const auto& j = jobs[group.jobs.front()];
                if (group.gxp.empty()) {
                    CompileResult result;
                    const double t = platform::now();
                    if (!compiler_available(&result.log) ||
                        !run_compiler(j.stage, j.source, j.defines, kCompileFastmath, kCompileFastprecision, result)) {
                        if (!stopped.exchange(true)) why = "Could not prepare " + j.label + ". " + result.log;
                        return;
                    }
                    const double seconds = platform::now() - t;
                    group.gxp = std::move(result.gxp);
                    std::lock_guard<platform::Mutex> lock(save_mutex);
                    compiler_seconds += seconds;
                    saved.emplace_back(j.key, wrap_entry(j.key, identity, group.gxp));
                    if (++compiled % checkpoint_interval == 0 && !save_checkpoint()) {
                        if (!stopped.exchange(true))
                            why = "Cannot save shaders. Check free space on ux0: and restart the game.";
                        return;
                    }
                }
                for (unsigned i : group.jobs)
                    entries[i] = {jobs[i].key, wrap_entry(jobs[i].key, identity, group.gxp)};
                const unsigned n = unsigned(group.jobs.size());
                const unsigned count = done.fetch_add(n) + n;
                if (inline_run && count < total && !progress(count, total)) {
                    why = "Shader preparation interrupted.";
                    stopped.store(true);
                    return;
                }
                if (count / 50 != (count - n) / 50) RLOG("shacccg", "preparing shaders %u/%u", count, total);
            }
        };

        auto worker = [&] {
            CompilerScratch cache;
            compile_jobs(false);
        };
        // Keep ticking the screen during slow jobs. If a thread cannot start, use the
        // workers already running, or update between jobs if no stack was available.
        platform::NativeThread workers[kMaxShaderWorkers];
        const unsigned wanted = shader_worker_count(std::getenv("RADICAL_SHADER_WORKERS"), unsigned(groups.size()));
        unsigned started = 0;
        using Priority = platform::NativeThread::Priority;
        while (started < wanted) {
            // Let the progress display preempt the worker on the last application core.
            const auto priority = started + 1 == kMaxShaderWorkers ? Priority::Low : Priority::Normal;
            if (!workers[started].start("radical_shader", worker, 1024 * 1024, priority)) break;
            ++started;
        }
        RLOG("shacccg", "compiler workers: %u", started);
        if (!started) compile_jobs(true);
        while (!stopped.load()) {
            const unsigned n = done.load();
            if (n == total) break;
            const double deadline = platform::now() + 1.0 / 30;
            if (!progress(n, total)) {
                if (!stopped.exchange(true)) why = "Shader preparation interrupted.";
                break;
            }
            platform::sleep_until(deadline);
        }
        for (auto& thread : workers) thread.join();
        {
            std::lock_guard<platform::Mutex> lock(g_mutex);
            g_stats.runtime_compiles += compiled;
            g_stats.misses += compiled;
            g_stats.runtime_cache_hits += reused;
        }
        if (stopped.load()) {
            if (compiled % checkpoint_interval != 0) save_checkpoint();
            return false;
        }
        pack = encode_cache_pack(entries);
        if (!valid_launch_pack(jobs, pack, identity, why)) return false;
        const double publish = platform::now();
        if (!write_file(pack_path, pack)) {
            if (compiled % checkpoint_interval != 0) save_checkpoint();
            return why = "Cannot save the shader pack. Check free space on ux0: and restart the game.", false;
        }
        sceIoRemove(checkpoint.c_str());
        sceIoRemove((checkpoint + ".tmp").c_str());
        write_seconds += platform::now() - publish;
        progress(total, total);
        RLOG("shacccg", "prepared %u shaders (%u compiled) in %.2f s", total, compiled, platform::now() - start);
        RLOG("shacccg", "%u groups, %u reused; compiler %.2f worker-s, cache reads %.2f s, writes %.2f s",
             unsigned(groups.size()), reused, compiler_seconds, read_seconds, write_seconds);
    }
    // Install the verified bytes directly. Optional render paths use this same resident
    // index for has_precompiled_entry() and load_precompiled() as for a shipped pack.
    set_precompiled_cache_dir(pack_path);
    std::lock_guard<platform::Mutex> lock(g_mutex);
    if (!parse_cache_pack_index(pack.data(), pack.size(), pack.size(), g_pack_index, why)) return false;
    g_pack_bytes = std::move(pack);
    g_precompiled_loaded = true;
    return true;
}

bool compile_for_tests(Stage stage, const std::string& source, const std::vector<std::string>& defines, int fastmath,
                       int fastprecision, CompileResult& out) {
    const double t0 = platform::now();
    out = CompileResult();
    std::string why;
    if (!compiler_available(&why)) {
        out.log = why;
        return false;
    }
    const bool ok = run_compiler(stage, source, defines, fastmath, fastprecision, out);
    out.seconds = platform::now() - t0;
    return ok;
}

}  // namespace radical::gfx::gxm
