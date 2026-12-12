// The PS Vita GPU time of each frame, estimated from a PC run (RADICAL_GPU_COST=1; docs/gpu-cost.md).
//
// A device that can count what each draw shades (D3D11: a pipeline-statistics query around every draw, read back a few
// frames later) hands each finished frame's draws here. This module scales the pixels to the Vita's screen, weighs them
// by what the Vita's own fragment program for the draw costs (its GXP from a pre-compiled shader cache: instructions
// and texture reads), applies the fitted model and writes one row a frame to gpu-cost.tsv beside frames.tsv, with the
// frame's largest contributors. Off unless RADICAL_GPU_COST=1; then nothing in a run changes but what is written.
//
// Environment (read once):
//   RADICAL_GPU_COST=1                      on
//   RADICAL_GPU_COST_SHADERS=<file>         a Vita shader cache pack (shader-cache.bin, gfx/gxm/shader_cache.h) whose
//                                           GXPs weigh each draw; without it every program gets the default weight
//   RADICAL_GPU_COST_TARGET_SCALE=<l>=<w>x<h>,...  the pass labelled <l> (a camera's name) draws into a <w>x<h> target
//                                           on the Vita, whatever its size on PC (a port's masks at a quarter of the
//                                           screen: 240x136); <l>=<f> instead: <f> times the screen-scaled size a side
//   RADICAL_GPU_COST_DUMP=<first>-<last>    also write every draw of those frames to gpu-cost-draws.tsv
// Everything here runs on the main thread.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace radical::gfx {
class Program;
}

namespace radical::gfx::gpu_cost {

bool enabled();

// The renderer's frame (render::frame_number()) and pass: a camera's name, "PostProcess", "UiCanvas",
// "FinalResolve", or null between passes. Draws made outside the renderer's frame count to the next present.
void begin_frame(int frame);
void set_label(const char* label);
int current_frame();
uint16_t current_label();

// Which Vita fragment program a PC pixel shader stands for: the GXP cache key of the Cg program GXM runs for it
// (gfx/gxm/shader_cache.h cache_key), or none when no Cg program covers it (the Vita draws nothing there). The first
// call for a program wins. forget() when the program is destroyed.
void set_fragment_key(const Program* ps, uint64_t gxp_key);
void set_fragment_none(const Program* ps);
bool fragment_known(const Program* ps);
void forget(const Program* ps);
// A program's lasting index for an Op: frames are estimated a few frames after they are drawn, when the program may
// be gone. Keeps its name and what set_fragment_key said about it (now or later). -1 for null.
int program_index(const Program* ps);

enum class OpKind : uint8_t { Draw, Clear, Copy };

// One thing a frame did to a target, as the device saw it.
struct Op {
    OpKind kind = OpKind::Draw;
    uint16_t label = 0;
    bool blend = false;    // blending reads the target
    bool color = true;     // writes colour (a colour mask other than 0)
    int program = -1;      // program_index of the draw's pixel shader
    uint64_t target = 0;   // the device's id of the colour (or depth) target; 0: the back buffer
    int target_w = 0, target_h = 0;
    uint32_t vertices = 0;
    uint64_t pixels = 0;   // PC pixels shaded (draws), or covered (clears and copies)
};

// A frame's operations, in the order the device made them, once their pixel counts are known. screen_w/h: the PC's
// back buffer, which the Vita's 960x544 replaces.
void frame_done(int frame, const std::vector<Op>& ops, int screen_w, int screen_h);

// Where gpu-cost.tsv goes (the folder of frames.tsv); set before the first frame is done.
void set_output_folder(const std::string& folder);
// Writes the last rows and logs the run's summary.
void finish();

// The model (docs/gpu-cost.md): milliseconds of Vita GPU time for a frame's features. Exposed for the tests.
struct Features {
    double draws = 0, passes = 0;
    double mpx = 0, mpx_blend = 0;  // Vita pixels shaded / 1e6, and those of them that blend
    double mpx_instr = 0, mpx_tex = 0, mpx_dep = 0;  // ... times the program's instructions, samplers, dependent reads
    double kvert = 0;  // vertices drawn (index count) / 1e3
    double mpass = 0;  // Vita pixels of the targets of the frame's passes / 1e6
    double mpx_clear = 0, mpx_copy = 0;
};
double estimate_ms(const Features& f);

// A GXP's cost figures (instructions of its primary program, the sampler parameters it reads); false if the blob is
// no GXP.
struct GxpCost {
    uint32_t instructions = 0;
    uint32_t samplers = 0;
    uint32_t dependent_reads = 0;
};
bool gxp_cost(const uint8_t* gxp, size_t size, GxpCost& out);

// The pass labels seen so far, by id (0 is "(none)").
const std::string& label_name(uint16_t id);

}  // namespace radical::gfx::gpu_cost
