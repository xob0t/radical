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
// port can use a value only when the game's program has it). The table is built on every target,
// so the PC can name the programs GXM runs (cg_program_digest).
struct CgPort {
    const char* shader;
    int pass;
    const char* vertex;
    const char* fragment;
};
const CgPort* find_cg_port(const std::string& shader, int pass);
const std::vector<CgPort>& cg_ports();

// The defines a variant's Cg port is compiled with: its keywords, then HAS_<name> for each
// constant of the layout.
std::vector<std::string> cg_defines(const ProgramKey& key, const gfx::ProgramLayout& layout);

// The options SceShaccCg compiles every port with, as text (gfx/gxm/shader_compiler.cpp sets
// exactly these and refuses to compile if its own text differs).
extern const char* const kCgCompileOptions;

// The digest of the program GXM runs for a variant: SHA-256 of a schema tag, the stage and its
// profile, the compile options, the port's source for the stage, the defines, and the binding
// layout (every constant's name, slot, offset and size, every texture's name, slot and sampler
// slot). It is what the console's compiler is given, so any change to the port, its defines or
// the bindings the renderer fills changes it. A texture pack's pass declaration names it for GXM
// (render/texture_pack_manifest.h). False if the shader pass has no port.
bool cg_program_digest(const ProgramKey& key, const gfx::ProgramLayout& layout, uint8_t out[32]);

}  // namespace radical::render
