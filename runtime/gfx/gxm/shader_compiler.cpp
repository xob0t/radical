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

namespace radical::gfx::gxm {

namespace {

const char* const kModulePaths[] = {"ur0:data/libshacccg.suprx", "ur0:data/external/libshacccg.suprx"};

std::mutex g_mutex;
int g_state = 0;  // 0 not tried, 1 loaded, -1 missing
std::string g_why;
std::string g_cache_dir = "ux0:data/radical/shader-cache";

void* compiler_malloc(unsigned int n) { return std::malloc(n); }

uint64_t fnv1a(uint64_t h, const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

void make_dirs(const std::string& path) {
    for (size_t i = 0; i < path.size(); i++)
        if (path[i] == '/') sceIoMkdir(path.substr(0, i).c_str(), 0777);
    sceIoMkdir(path.c_str(), 0777);
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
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
    SceUID fd = sceIoOpen(tmp.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return false;
    bool ok = sceIoWrite(fd, data.data(), SceSize(data.size())) == int(data.size());
    sceIoClose(fd);
    if (!ok) return false;
    sceIoRemove(path.c_str());
    return sceIoRename(tmp.c_str(), path.c_str()) >= 0;
}

// The compiler reads its one source through this callback.
SceShaccCgSourceFile g_source;
SceShaccCgSourceFile* open_source(const char* name, const SceShaccCgSourceLocation*, const SceShaccCgCompileOptions*,
                                  const char** error) {
    if (std::strcmp(name, g_source.fileName) == 0) return &g_source;
    if (error) *error = "only the program's own source can be opened";
    return nullptr;
}

}  // namespace

bool compiler_available(std::string* why) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_state == 0) {
        g_state = -1;
        for (const char* path : kModulePaths) {
            SceIoStat st;
            if (sceIoGetstat(path, &st) < 0) continue;
            int status = 0;
            SceUID m = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, &status);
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

bool compile(Stage stage, const std::string& source, const std::vector<std::string>& defines, CompileResult& out) {
    const double t0 = platform::now();
    out = CompileResult();
    uint64_t h = 1469598103934665603ull;
    const char* profile = stage == Stage::Vertex ? "sce_vp_psp2" : "sce_fp_psp2";
    h = fnv1a(h, profile, std::strlen(profile) + 1);
    h = fnv1a(h, source.data(), source.size());
    for (const std::string& d : defines) h = fnv1a(h, d.c_str(), d.size() + 1);
    char name[64];
    std::snprintf(name, sizeof name, "/%016llx.gxp", (unsigned long long)h);
    std::string cache_path;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        cache_path = g_cache_dir + name;
    }
    if (read_file(cache_path, out.gxp) && out.gxp.size() > 16 && std::memcmp(out.gxp.data(), "GXP", 3) == 0) {
        out.from_cache = true;
        out.seconds = platform::now() - t0;
        return true;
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
    opt.entryFunctionName = "main";
    std::vector<const char*> defs;
    for (const std::string& d : defines) defs.push_back(d.c_str());
    opt.macroDefinitionCount = SceUInt32(defs.size());
    opt.macroDefinitions = defs.empty() ? nullptr : defs.data();
    opt.locale = SCE_SHACCCG_ENGLISH;
    opt.useFx = 1;
    opt.optimizationLevel = 3;
    opt.useFastmath = 0;  // keep IEEE results where the batcher relies on them
    opt.useFastprecision = 0;
    opt.useFastint = 0;
    opt.warningLevel = 1;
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
    make_dirs(g_cache_dir);
    if (!write_file(cache_path, out.gxp)) RWARN("shacccg", "could not write %s", cache_path.c_str());
    return true;
}

}  // namespace radical::gfx::gxm
