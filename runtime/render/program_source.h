// Where a shader pass's device programs come from.
//
// On PC the game's own DXBC goes to the device. On the Vita there is no DXBC: each program is
// a Cg port of the shader (render/vita_programs.cpp), compiled to GXP by the console's compiler
// (gfx/gxm) and bound through the same reflection data the game ships, by name. A shader
// without a port draws nothing on the Vita and says so once in the log.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "gfx/device.h"

namespace radical::render {

struct ProgramKey {
    std::string shader;                 // ShaderLab name ("Unlit/NormalShader")
    int pass = 0;                       // index in the active subshader
    gfx::Stage stage = gfx::Stage::Vertex;
    std::vector<std::string> keywords;  // the variant's keywords
};

std::unique_ptr<gfx::Program> make_program(gfx::Device* dev, const ProgramKey& key, const uint8_t* dxbc, size_t dxbc_size,
                                           const gfx::ProgramLayout& layout);

// Vita: the Cg port of a shader pass, or null. Its source is compiled with each keyword of the
// variant defined, and HAS_<name> defined for every constant the reflection data lists (so a
// port can use a value only when the game's program has it).
struct CgPort {
    const char* shader;
    int pass;
    const char* vertex;
    const char* fragment;
};
const CgPort* find_cg_port(const std::string& shader, int pass);
const std::vector<CgPort>& cg_ports();

}  // namespace radical::render
