// Where a shader pass's device programs come from.
//
// On PC the game's own DXBC goes to the device. On the Vita there is no DXBC: each program is Cg, compiled to GXP by
// the console's compiler (gfx/gxm) and bound through the same reflection data the game ships, by name. The Cg comes
// from a registry (docs/vita-shaders.md) with two sources:
//
// - Radical's own programs for Unity's built-in shaders (render/builtin_cg.cpp): Sprites/Default, UI/Default, the
//   TextMeshPro SDF shaders, the legacy particle shaders, Hidden/BlitCopy and Hidden/Internal-Colored;
// - the game's programs, from its port: a manifest (cg-programs.txt) and the Cg files it names, loaded by the host
//   before the game's shaders load (load_cg_programs). A game's program wins over a built-in one.
//
// A shader pass with no program draws nothing on the Vita and says so once in the log.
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
    // True when the ShaderPass blends RGB with BlendMode.SrcAlpha (straight alpha, e.g. Unity 5.x-2019.x UI/Default)
    // rather than BlendMode.One (premultiplied alpha, e.g. Unity 2020+ UI/Default).
    bool pass_straight_alpha = false;
};

std::unique_ptr<gfx::Program> make_program(gfx::Device* dev, const ProgramKey& key, const uint8_t* dxbc, size_t dxbc_size,
                                           const gfx::ProgramLayout& layout);

// One Cg program pair for a shader pass. Its source is compiled with each keyword of the variant defined, and HAS_<name>
// defined for every constant the reflection data lists (so a program can use a value only when the game's program has
// it). It is for the variants of `shader`'s pass `pass` that have every keyword in `keywords` (none: every variant),
// and when `allowed_keywords` is non-empty, only variants whose keywords are all in `allowed_keywords` (used for
// multi-compile uber shaders where only a subset of features is implemented on the Vita).
// The registry is built on every target, so the PC can name the programs GXM runs (cg_program_digest).
struct CgProgram {
    std::string shader;
    int pass = 0;
    std::vector<std::string> keywords;
    std::vector<std::string> allowed_keywords;  // empty: any extra keyword allowed
    std::string vertex;    // Cg source of the vertex program
    std::string fragment;  // and of the fragment program
    bool game = false;     // from the game's port (load_cg_programs), not one of Radical's built-ins
    // The manifest's optional seventh field (`blend=... op=...`): the blend factors and ops this program draws with,
    // in place of its pass's (the write mask stays the pass's). A device without GrabPass draws a grab-based blend
    // mode (Overlay, Multiply, Darken, ...) with the blend unit instead: docs/vita-shaders.md, "Blend modes without
    // GrabPass". The PC runs the game's own DXBC with the pass's state and its grabs, so it applies to Cg programs only.
    bool has_blend = false;
    gfx::BlendState blend;
    // True when consecutive XY-planar SpriteRenderers sharing the same single-pass LightBlock can batch by
    // CPU-transforming vertices into world space (world = identity, fixed (0, 0, -1) sprite normal).
    bool allows_lit_sprite_batch = false;
    // True when a ForwardAdd fragment program supports an alternate custom-cookie spot variant compiled with
    // RADICAL_SPOT_COOKIE (Unity selects the SPOT variant for both default and custom spot cookies).
    bool has_spot_cookie_variant = false;
    // True when a ForwardAdd vertex program mirrors light-type keywords and HAS__LightMatrix0 from its paired
    // fragment variant (needed for pre-5.4 shaders where _LightMatrix0 or light keywords appear only in the FS).
    bool cross_stage_light_defines = false;
    // The built-in diffuse sprite pair uses identical positions, UVs and tinted texture alpha in base and add.
    // Its default SPOT variant has zero RGB outside the analytic cone. Port programs do not inherit this.
    bool sprite_spot_scissor = false;
    // True when a built-in UI fragment program defaults to premultiplied output (Unity 2020+ UI/Default:
    // Blend One OneMinusSrcAlpha) and must define RADICAL_UI_STRAIGHT when the ShaderPass blends straight alpha
    // (Unity 5.x-2019.x UI/Default: Blend SrcAlpha OneMinusSrcAlpha).
    bool match_pass_alpha_mode = false;
    // True only for Radical's built-in unlit Sprites/Default program, whose VS/FS formula guarantees
    // (0, 0, 0, 0) output for bounded finite color.rgb with exact color.a == 0.0f. Port programs never inherit this.
    bool zero_alpha_sprite_cull = false;
};

// Parses a manifest's seventh field into `out` (has_blend set); false with `error` when it isn't
// `blend=<src>:<dst> [blend_alpha=<src>:<dst>] [op=<op>] [op_alpha=<op>]` with UnityEngine.Rendering.BlendMode and
// BlendOp names (Add, Subtract, ReverseSubtract, Min, Max). Without blend_alpha the alpha factors are the colour's;
// without op_alpha the alpha op is op's.
bool parse_cg_blend(const std::string& field, CgProgram& out, std::string& error);

// The program for a variant: of the game's programs for its shader and pass whose keywords the variant all has, the
// one with the most keywords (the first listed of those); if the game has none, the same among the built-ins. Null if
// neither has one.
const CgProgram* find_cg_program(const std::string& shader, int pass, const std::vector<std::string>& keywords);
inline const CgProgram* find_cg_program(const ProgramKey& key) { return find_cg_program(key.shader, key.pass, key.keywords); }
// The one program a vertex and a fragment variant drawn together both run: the program for the keywords of both. Each
// stage's variant can lack keywords the other has (Unity strips a keyword from the stage that doesn't use it), so
// each stage's own program can be another, and two programs' stages needn't agree on what passes between them.
const CgProgram* find_cg_pair_program(const std::string& shader, int pass, const std::vector<std::string>& vertex_keywords,
                                      const std::vector<std::string>& fragment_keywords);
// The program a pair runs, given each stage's own: theirs when both stages have the same keywords (so the same
// program), else find_cg_pair_program's. Same own programs don't settle it: a vertex-only and a fragment-only keyword
// can each fall back to the general program while a program for both exists.
const CgProgram* pick_cg_pair_program(const CgProgram* vertex_own, const CgProgram* fragment_own,
                                      const std::string& shader, int pass, const std::vector<std::string>& vertex_keywords,
                                      const std::vector<std::string>& fragment_keywords);

// Radical's programs for Unity's built-in shaders (render/builtin_cg.cpp).
const std::vector<CgProgram>& builtin_cg_programs();
// The game's programs, as the last load_cg_programs left them.
const std::vector<CgProgram>& game_cg_programs();
// True when either the game's programs or the built-ins register at least one Cg program for `shader`.
bool has_cg_program_for_shader(const std::string& shader);
// All registered Cg programs (game first, then built-in) for `shader`.
void collect_cg_programs_for_shader(const std::string& shader, std::vector<const CgProgram*>& out);

// Reads a game port's Cg programs: the manifest at `manifest` and the files it names, relative to its folder
// (docs/vita-shaders.md, "The manifest"). All or nothing: on any error nothing changes and `error` says why. On
// success they replace the game's programs. Call it before the game's shaders load: a program's digest and its GXP are
// made when its shader loads.
bool load_cg_programs(const std::string& manifest, std::string& error);
// Parses a manifest's text. `read` gives a named file's bytes (false: it can't be read); each distinct validated file
// name is read at most once per call, and successful reads are reused only within that call. Used by load_cg_programs
// and by the tests.
bool parse_cg_programs(const std::string& text, bool (*read)(void* ctx, const std::string& name, std::string& out),
                       void* ctx, std::vector<CgProgram>& out, std::string& error);
// Drops the game's programs (tests).
void clear_game_cg_programs();

// The defines a variant's Cg program is compiled with: its keywords, then HAS_<name> for each constant of the layout,
// then any extra defines (deduplicated).
std::vector<std::string> cg_defines(const ProgramKey& key, const gfx::ProgramLayout& layout,
                                    const std::vector<std::string>& extra = {});
// The same for a specific CgProgram: also adds RADICAL_UI_STRAIGHT on the fragment stage when `program` has
// match_pass_alpha_mode and `key.pass_straight_alpha` is set.
std::vector<std::string> cg_defines(const CgProgram& program, const ProgramKey& key, const gfx::ProgramLayout& layout,
                                    const std::vector<std::string>& extra = {});

// Extra defines needed on a ForwardAdd vertex variant so its varyings and world-to-light uniform match its paired
// fragment variant (for older Unity shaders where light keywords or _LightMatrix0 only exist in the fragment stage).
std::vector<std::string> forward_add_vs_extra_defines(const ProgramKey& vs_key, const gfx::ProgramLayout& vs_layout,
                                                      const ProgramKey& ps_key, const gfx::ProgramLayout& ps_layout);

// The options SceShaccCg compiles every program with, as text (gfx/gxm/shader_compiler.cpp sets exactly these and
// refuses to compile if its own text differs).
extern const char* const kCgCompileOptions;

// The digest of the program GXM runs for a variant: SHA-256 of a schema tag, the stage and its profile, the compile
// options, the program's source for the stage, the defines, and the binding layout (every constant's name, slot, offset
// and size, every texture's name, slot and sampler slot). It is what the console's compiler is given, so any change to
// the program, its defines or the bindings the renderer fills changes it; where the program came from (built-in or the
// game's) is not part of it. A texture pack's pass declaration names it for GXM (render/texture_pack_manifest.h). False
// if the shader pass has no program.
bool cg_program_digest(const ProgramKey& key, const gfx::ProgramLayout& layout, uint8_t out[32]);
// The same for a given program's stage `key.stage`, compiled with the defines of `key`, `layout` and `extra`.
void cg_program_digest(const CgProgram& program, const ProgramKey& key, const gfx::ProgramLayout& layout, uint8_t out[32],
                       const std::vector<std::string>& extra = {});

// Compiles a given program's stage `key.stage` for the device, with the defines of `key`, `layout` and `extra` (the
// Vita; null on a device that doesn't run Cg, or if it fails, which the log says).
std::unique_ptr<gfx::Program> make_cg_program(gfx::Device* dev, const CgProgram& program, const ProgramKey& key,
                                              const gfx::ProgramLayout& layout,
                                              const std::vector<std::string>& extra = {});

// Loads and attaches an optional precompiled RADICAL_RIGID_VS companion vertex program at most once.
// Never falls back to runtime compilation or retries if the precompiled entry is missing, damaged, or
// rejected by the device.
using PrecompiledCgLoader = bool (*)(void* ctx, const std::string& label, const std::string& source,
                                     const std::vector<std::string>& defines, std::vector<uint8_t>& out_gxp);
bool try_attach_precompiled_rigid_vertex_program(gfx::Device* dev, gfx::Program* base_vs, const CgProgram& program,
                                                 const ProgramKey& key, const gfx::ProgramLayout& layout,
                                                 const std::vector<std::string>& extra, PrecompiledCgLoader loader,
                                                 void* loader_ctx = nullptr);

}  // namespace radical::render
