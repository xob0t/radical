#include "render/program_source.h"

#include <set>

#include "core/log.h"

#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif

namespace radical::render {

const CgPort* find_cg_port(const std::string& shader, int pass) {
    for (const CgPort& p : cg_ports())
        if (shader == p.shader && pass == p.pass) return &p;
    return nullptr;
}

#ifndef __vita__

std::unique_ptr<gfx::Program> make_program(gfx::Device* dev, const ProgramKey& key, const uint8_t* dxbc, size_t dxbc_size,
                                           const gfx::ProgramLayout& layout) {
    (void)key;
    return dev ? dev->create_program(key.stage, dxbc, dxbc_size, &layout) : nullptr;
}

const std::vector<CgPort>& cg_ports() {
    static const std::vector<CgPort> none;
    return none;
}

#else

std::unique_ptr<gfx::Program> make_program(gfx::Device* dev, const ProgramKey& key, const uint8_t*, size_t,
                                           const gfx::ProgramLayout& layout) {
    if (!dev) return nullptr;
    const CgPort* port = find_cg_port(key.shader, key.pass);
    if (!port) {
        static std::set<std::string> warned;
        if (warned.insert(key.shader).second)
            RWARN("shader", "%s: no Cg port of pass %d for the Vita: it draws nothing", key.shader.c_str(), key.pass);
        return nullptr;
    }
    std::vector<std::string> defines = key.keywords;
    std::set<std::string> seen;
    for (const auto& c : layout.constants) {
        std::string d = "HAS_" + c.name;
        for (char& ch : d)
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_')) ch = '_';
        if (seen.insert(d).second) defines.push_back(d);
    }
    const bool vertex = key.stage == gfx::Stage::Vertex;
    std::string list;
    for (const std::string& d : defines) list += (list.empty() ? "" : " ") + d;
    // A cached program the device rejects is compiled again, once.
    for (int attempt = 0; attempt < 2; attempt++) {
        gfx::gxm::CompileResult r;
        if (!gfx::gxm::compile(key.stage, vertex ? port->vertex : port->fragment, defines, r, attempt > 0)) {
            RERROR("shader", "%s pass %d %s program: Cg to GXP failed: %s", key.shader.c_str(), key.pass,
                   vertex ? "vertex" : "fragment", r.log.c_str());
            return nullptr;
        }
        RLOG("shader", "%s pass %d %s program: %zu bytes of GXP, %s in %.1f ms (defines: %s)", key.shader.c_str(), key.pass,
             vertex ? "vertex" : "fragment", r.gxp.size(), r.from_cache ? "from the cache" : "compiled", r.seconds * 1000,
             list.empty() ? "none" : list.c_str());
        if (!r.log.empty()) RLOG("shader", "compiler: %s", r.log.c_str());
        if (auto p = dev->create_program(key.stage, r.gxp.data(), r.gxp.size(), &layout)) return p;
        if (!r.from_cache) return nullptr;
        RWARN("shader", "%s pass %d: the device rejected the cached program; compiling it again", key.shader.c_str(), key.pass);
    }
    return nullptr;
}

#endif

}  // namespace radical::render
