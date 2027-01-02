// The sceGxm backend of gfx::Device, for the PS Vita (vitasdk). See gfx/device.h for the
// contract and gfx/gxm/gxm.h for what it adds.
//
// Shape, kept small on purpose:
// - Memory: two heaps of kernel memory blocks, each block mapped for the GPU once and
//   suballocated first-fit. CDRAM for render targets, the display ring and textures (LPDDR when
//   CDRAM is full); LPDDR uncached for vertex and index data and depth.
// - Display: three 960x544 A8B8G8R8 buffers in CDRAM on the display queue; the queue's
//   callback flips on the vblank and waits `vsync` vblanks, so present() paces like D3D's.
// - Scenes: GXM draws inside a scene per render target. A scene starts at the first clear or
//   draw after set_render_target and ends at the next target change, a read-back, or present.
//   Depth isn't kept across scenes (GXM's default: on-chip only), colour is.
// - Programs: GXP blobs, registered with the shader patcher. Vertex programs are patched per
//   vertex layout, fragment programs per blend state, both cached. Constants reach GXP uniforms
//   through the program's ProgramLayout, by name: set_constants keeps each slot's bytes, and a
//   draw copies the members its programs read into GXM's default uniform buffers.
// - Buffers: static ones are written in place (the caller fences, BufferUsage). Dynamic ones
//   get fresh memory when they start over (offset 0, or update_buffer) while a draw still in
//   flight reads the old memory, which goes back to the heap once its fence passes; so no
//   write ever waits for the GPU.
// - Fences: every scene ends with a fragment notification that writes its number to one
//   notification word; fence n is done once the word reaches n. Scene 1 is a sentinel that is
//   complete from the start (the word starts at 1); real scenes are numbered from 2.
// - Failure: a scene that can't be ended or a GPU that doesn't finish loses the device. It then
//   draws nothing, and memory the GPU may still own is never reused.
#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/dmac.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/system_param.h>

#if defined(__GNUC__) || defined(__clang__)
#define RADICAL_GXM_COLD_NOINLINE __attribute__((noinline, cold))
#else
#define RADICAL_GXM_COLD_NOINLINE
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/env_switch.h"
#include "core/log.h"
#include "core/mutex.h"
#include "core/platform.h"
#include "core/profile.h"
#include "core/trophy.h"
#include "gfx/device.h"
#include "gfx/instance_inputs.h"
#include "gfx/transient_pool.h"
#include "gfx/winding.h"
#include "gfx/gxm/gxm.h"
#include "gfx/gxm/gxm_backbuffer_clear.h"
#include "gfx/gxm/gxm_image.h"
#include "gfx/gxm/gxm_memory.h"
#include "gfx/gxm/gxm_mips.h"
#include "gfx/gxm/gxm_opaque_viewport.h"
#include "gfx/gxm/gxm_surface_keep.h"
#include "gfx/gxm/gxm_swizzle.h"
#include "gfx/gxm/gxm_draw_cache.h"
#include "gfx/gxm/gxm_program_reflect.h"
#include "gfx/gxm/gxm_uniform_cache.h"
#include "gfx/gxm/gxm_secondary.h"
#include "gfx/gxm/gxm_vertex_key.h"

namespace radical::gfx {

namespace {

constexpr int kDisplayWidth = 960, kDisplayHeight = 544, kDisplayStride = 960;
constexpr int kDisplayBuffers = 3;
constexpr int kMaxPendingSwaps = 2;
constexpr size_t kCdramBlock = size_t(16) << 20;  // the CDRAM heap's shared blocks
constexpr int kSlots = 16;
// Empty scenes read_pixels runs on the target before copying, for Vita3K's surface sync.
constexpr int kReadbackScenes = 2;

size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

// sceGxm does not support anisotropic filtering, so omit s.aniso to avoid spurious
// sampler rebinds and descriptor rewrites when only aniso differs.
inline uint32_t pack_sampler_key(const Sampler& s) {
    return uint32_t(s.filter) | (uint32_t(s.wrap_u) << 8) | (uint32_t(s.wrap_v) << 16);
}

// --- memory ----------------------------------------------------------------------------------

// This frame's kernel memory block work (gxm::take_frame_figures): blocks made (allocated and
// mapped for the GPU) and released (unmapped and freed), and their time. What test tooling does
// (profile::Excluded: the screenshots) isn't counted, as it isn't in the frame's work.
struct BlockFigures {
    uint64_t made = 0, released = 0;
    double seconds = 0;
};
BlockFigures g_blocks;
BlockFigures g_blocks_ignored;  // the same, inside an Excluded scope
BlockFigures& frame_blocks() { return profile::excluding() ? g_blocks_ignored : g_blocks; }

enum class AllocKind : uint8_t { Texture, Depth, Buffer, Transient };

struct Allocation {
    uint8_t* ptr = nullptr;
    size_t size = 0;
    int heap = -1;  // 0 CDRAM, 1 LPDDR
    AllocKind kind = AllocKind::Texture;
    explicit operator bool() const { return ptr != nullptr; }
};

// TEST-ONLY (gxm::cap_cdram_blocks_for_tests): the kernel memory the CDRAM heap's blocks may hold, 0 for no cap.
size_t g_cdram_block_cap = 0;
bool g_common_dialog_active = false;

class VitaBlockBackend final : public gxm::BlockBackend {
public:
    VitaBlockBackend(SceKernelMemBlockType type, const char* name) : type_(type), name_(name) {
        if (type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW) cap_ = g_cdram_block_cap;
    }

    // A kernel memory block, mapped for the GPU. On a console this takes tens of milliseconds (27-61 ms seen for 4 and
    // 16 MiB), so each is logged with its time.
    gxm::BlockHandle alloc_block(size_t size, bool own, bool quiet) override {
        const double t0 = platform::now();
        if (cap_ && held_ + size > cap_) {
            if (!quiet) RWARN("gxm", "%s: block of %zu KiB refused: past the test cap on CDRAM blocks (%zu KiB held)",
                              name_, size >> 10, held_ >> 10);
            return {};
        }
        SceUID uid = sceKernelAllocMemBlock(own ? "radical_gxm_own" : "radical_gxm_heap", type_, SceSize(size), nullptr);
        if (uid < 0) {
            frame_blocks().seconds += platform::now() - t0;
            if (!quiet) RWARN("gxm", "%s: sceKernelAllocMemBlock(%zu KiB) failed: 0x%08x", name_, size >> 10, unsigned(uid));
            return {};
        }
        void* base = nullptr;
        sceKernelGetMemBlockBase(uid, &base);
        const double t1 = platform::now();
        int r = sceGxmMapMemory(base, SceSize(size), SceGxmMemoryAttribFlags(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE));
        const double t2 = platform::now();
        frame_blocks().seconds += t2 - t0;
        if (r >= 0) {
            frame_blocks().made++;
            RLOG("gxm", "%s: block of %zu KiB%s made: allocated in %.1f ms, mapped in %.1f ms", name_, size >> 10,
                 own ? " (one allocation's own)" : "", (t1 - t0) * 1000, (t2 - t1) * 1000);
        }
        if (r < 0) {
            if (!quiet) RERROR("gxm", "%s: sceGxmMapMemory failed: 0x%08x", name_, unsigned(r));
            sceKernelFreeMemBlock(uid);
            return {};
        }
        held_ += size;
        return {int32_t(uid), static_cast<uint8_t*>(base)};
    }

    void free_block(gxm::BlockHandle h, size_t size, bool own) override {
        held_ -= std::min(held_, size);
        const double t0 = platform::now();
        sceGxmUnmapMemory(h.base);
        const double t1 = platform::now();
        sceKernelFreeMemBlock(SceUID(h.uid));
        const double t2 = platform::now();
        frame_blocks().seconds += t2 - t0;
        frame_blocks().released++;
        RLOG("gxm", "%s: block of %zu KiB%s released: unmapped in %.1f ms, freed in %.1f ms", name_, size >> 10,
             own ? " (one allocation's own)" : "", (t1 - t0) * 1000, (t2 - t1) * 1000);
    }

    void log_bad_free(const char* name, void* ptr) override {
        RERROR("gxm", "%s: free of %p, which no block holds", name, ptr);
    }

    size_t cap_remaining() const {
        if (!cap_) return SIZE_MAX;
        return cap_ > held_ ? cap_ - held_ : 0;
    }

    void note_detached_free(size_t size) noexcept { held_ -= std::min(held_, size); }

private:
    SceKernelMemBlockType type_;
    const char* name_;
    size_t cap_ = 0;   // RADICAL_VITA_GXM_CDRAM_CAP_MIB, 0 for none
    size_t held_ = 0;  // the bytes of the blocks made and not yet freed
};

class Heap {
public:
    Heap(SceKernelMemBlockType type, size_t block_size, size_t granule, const char* name)
        : backend_(type, name), heap_(backend_, block_size, granule, name) {}

    uint8_t* alloc(size_t size, size_t align, size_t& got) { return heap_.alloc(size, align, got); }
    void free(uint8_t* p, size_t size) { heap_.free(p, size); }
    size_t release_empty_shared() { return heap_.release_empty_shared(); }
    size_t detach_empty_shared(gxm::GxmHeap::DetachedBlock* out, size_t max_out) noexcept {
        return heap_.detach_empty_shared(out, max_out);
    }
    void note_detached_free(size_t size) noexcept { backend_.note_detached_free(size); }
    size_t trim_empty_shared(size_t target_release_bytes, uint64_t current_frame, uint64_t idle_frames,
                             bool include_upload_reserve = false) {
        return heap_.trim_empty_shared(target_release_bytes, current_frame, idle_frames, include_upload_reserve);
    }
    void set_frame(uint64_t frame) { heap_.set_frame(frame); }
    bool has_empty_shared() const { return heap_.has_empty_shared(); }
    bool needs_own_block(size_t size) const { return heap_.needs_own_block(size); }
    bool can_fit_shared(size_t size, size_t align, bool include_reserve = true) const {
        return heap_.can_fit_shared(size, align, include_reserve);
    }
    void drop_upload_reserve() { heap_.drop_upload_reserve(); }
    bool reserve_upload_block(uint64_t bytes, size_t largest, size_t kernel_free) {
        return heap_.reserve_upload_block(bytes, largest, kernel_free);
    }
    size_t cap_remaining() const { return backend_.cap_remaining(); }
    gxm::GxmHeap& raw() { return heap_; }
    const gxm::HeapStats& stats() const { return heap_.stats(); }
    std::vector<gxm::GxmHeap::BlockInfo> block_infos() const { return heap_.block_infos(); }
    const char* name() const { return heap_.name(); }
    void set_limit(size_t limit) { heap_.set_limit(limit); }
    size_t prewarm(size_t target_reserved) { return heap_.prewarm(target_reserved); }

private:
    VitaBlockBackend backend_;
    gxm::GxmHeap heap_;
};

// --- objects ---------------------------------------------------------------------------------

struct RenderTargetKey {
    int w, h;
    bool operator<(const RenderTargetKey& o) const { return w != o.w ? w < o.w : h < o.h; }
};

// What a depth surface's depth and stencil need to outlive its scenes. D3D11 keeps both across target switches and
// read-backs. GXM keeps them on chip: a scene starts from the background (depth 0, the far plane with reversed Z;
// stencil 0) unless it force-loads the surface, which needs the scene before to have force-stored it. GXM reads both
// modes at sceGxmBeginScene, before the scene's draws are known.
// A surface stores (`keep`) from its first stencil use, or from the first draw that tests depth or stencil that a
// split dropped. A storing scene loads only while depth or stencil may differ from the background. Until then the
// surface keeps GXM's defaults (no load, no store, no setter calls): a game whose cameras clear before they test,
// with no scene split in between, pays nothing.
using gxm::SurfaceKeep;

class GxmTexture : public Texture {
public:
    ~GxmTexture() override;
    SceGxmTexture tex{};
    Allocation mem;
    size_t texel_offset = 0;    // byte offset of texels inside mem (0 normally; 64 for P4, 1024 for P8)
    size_t stride = 0;          // bytes per row of mip 0 (linear), 0 for swizzled/tiled
    size_t tile_stride_px = 0;  // pixels per tile-row stride (32x32 tiled RTs)
    bool swizzled = false;
    bool tiled = false;
    bool linear_strided = false;  // initialized via sceGxmTextureInitLinearStrided (clamp only; MagFilter sets both)
    bool is_cube = false;         // initialized via sceGxmTextureInitCube (6 faces; clamp only)
    // Render targets.
    SceGxmColorSurface color{};
    SceGxmDepthStencilSurface depth{};
    bool is_color_target = false, is_depth_target = false;
    bool has_stencil = false;  // depth targets: the surface has 8 stencil bits (S8D24)
    bool sampleable_depth = false;  // depth targets with an initialized tiled SceGxmTexture view
    bool is_pot = false;       // precomputed power-of-two dimensions (for linear wrap clamping)
    int levels = 1;            // mip levels allocated (swizzled textures only; gxm_mips.h), of desc.mips asked for
    uint32_t written = 0;      // the levels update_texture has written, bit per level
    int sampled_levels = 1;    // the levels GXM samples: the written ones from 0 on, without a gap
    bool sampler_applied = false;
    uint32_t applied_sampler_key = 0;
    SurfaceKeep keep;  // depth targets
    bool ds_force_store = false;  // mirrors SceGxmDepthStencilSurface force-store mode
    bool ds_force_load = false;   // mirrors SceGxmDepthStencilSurface force-load mode
    // Colour targets: the last thing that wrote it was a clear of the whole target to clear_rgba (nothing has drawn
    // into, copied into or uploaded to it since), so a clear to the same colour changes nothing.
    bool clear_known = false;
    float clear_rgba[4] = {};
    // Colour targets start zero-initialized logically without a synchronous CPU memset on uncached CDRAM;
    // a full-viewport clear satisfies it directly, and any partial clear, draw, sample, readback, or copy
    // materializes the transparent-black clear first.
    bool needs_init_clear = false;
    uint64_t last_use = 0;    // the scene number of the last draw that read or wrote it
    uint64_t last_write = 0;  // the scene number of the last scene that rendered into it
    bool ever_used = false;
};

struct GridTexture final : GxmTexture {
    ~GridTexture() override { mem = {}; }
    static void operator delete(void* p) noexcept;
    static void operator delete(void* p, size_t) noexcept;
};

inline void GridTexture::operator delete(void* p) noexcept {
    TransientObjectPool<GridTexture>::deallocate(p);
}

inline void GridTexture::operator delete(void* p, size_t) noexcept {
    TransientObjectPool<GridTexture>::deallocate(p);
}

class GxmBuffer : public Buffer {
public:
    ~GxmBuffer() override;
    Allocation mem;     // the current memory
    uint8_t* base = nullptr;  // where draws read (mem.ptr, or transient memory after update_buffer)
    uint64_t last_use = 0;    // the scene number of the last draw that read `mem`
    bool counted = false;     // true once create_buffer added this buffer to counters()
};

class GxmProgram : public Program {
public:
    ~GxmProgram() override;
    std::vector<gxm::CameraCopy> camera_copies;
    bool skin_palette = false, per_camera = false;
    uint64_t serial = 0;  // unique per program for the device's life: the patch caches' key
    std::vector<uint8_t> blob;
    const SceGxmProgram* gxp = nullptr;
    SceGxmShaderPatcherId id = nullptr;
    struct Uniform {
        const SceGxmProgramParameter* param;
        int slot, offset;
        unsigned floats;    // the whole parameter, as GXM counts its components
        unsigned elements;  // > 1: an array copied by element, `floats` each, element e at offset + 16 e
    };
    struct Sampler {
        unsigned unit;
        int slot, sampler_slot;
    };
    struct Attribute {
        Semantic semantic;
        uint8_t index;
        unsigned reg;
        unsigned components;
    };
    std::vector<gxm::DirectUniform> direct_uniforms;
    std::vector<gxm::DirectF16Uniform> direct_f16_uniforms;
    std::vector<gxm::ZeroGap> zero_gaps;
    std::vector<Uniform> fallback_uniforms;
    // A vertex program's uniforms that its own reflection data doesn't have: read from the constants of the fragment
    // program it is drawn with, by name (docs/vita-shaders.md, "Constants only the fragment stage has"). A game's
    // vertex shader seldom reads its material's constants, so a port's Cg vertex program that works out per-draw
    // values for its fragment program (a colour's sRGB conversion, an angle's sine and cosine) finds them only there.
    struct CrossUniform {
        const SceGxmProgramParameter* param;
        std::string name;
        unsigned components, array;
    };
    std::vector<CrossUniform> cross_uniforms;
    // Fragment programs: their reflection's constants, which cross uniforms are looked up in.
    std::vector<ProgramLayout::Constant> constants;
    // Cached per-(vs, ps) resolved cross-uniform copy plans (allocated only when !cross_uniforms.empty())
    // so paired draws copy coalesced direct F32/F16 ranges from constants_[1] without per-uniform
    // sceGxmSetUniformDataF calls and can reuse the bound vertex UB across identical consecutive draws.
    struct CrossPlan {
        gxm::CrossUniformLayout layout;
        std::vector<Uniform> fallback_uniforms;
    };
    struct CrossPlanCache {
        static constexpr int kCap = 8;
        static_assert((kCap & (kCap - 1)) == 0, "CrossPlanCache::kCap must be a power of two");
        CrossPlan entries[kCap];
        uint8_t last = 0;
        uint8_t next = 0;
    };
    std::unique_ptr<CrossPlanCache> cross_plan_cache;
    std::vector<Sampler> samplers;
    bool reads_texture_slot(int slot) const override {
        // draw_bound indexes textures by the mapped source slot, not the GXP texture unit.
        for (const auto& s : samplers)
            if (s.slot == slot) return true;
        return false;
    }
    bool reads_constant_range(int slot, uint32_t offset, uint32_t bytes, const Program* paired_vs) const override {
        const auto* pvs = static_cast<const GxmProgram*>(paired_vs);
        if (gxm::reads_constant_range(*this, slot, offset, bytes, pvs)) return true;
        if (pvs && pvs->rigid_vs &&
            gxm::reads_constant_range(*this, slot, offset, bytes, static_cast<const GxmProgram*>(pvs->rigid_vs.get())))
            return true;
        if (rigid_vs && rigid_vs->reads_constant_range(slot, offset, bytes, paired_vs)) return true;
        return false;
    }
    std::optional<bool> reads_any_uniform(bool (*matches)(std::string_view)) const override {
        // The retained GXP includes default and secondary uniforms. `constants`
        // instead describes the source layout, including unused cross-stage inputs.
        const unsigned count = sceGxmProgramGetParameterCount(gxp);
        std::optional<bool> result = false;
        for (unsigned i = 0; i < count; ++i) {
            const auto* param = sceGxmProgramGetParameter(gxp, i);
            if (sceGxmProgramParameterGetCategory(param) != SCE_GXM_PARAMETER_CATEGORY_UNIFORM) continue;
            if (sceGxmProgramParameterGetContainerIndex(param) >= gxm::kSecondarySlots) {
                const SceGxmParameterType ptype = sceGxmProgramParameterGetType(param);
                const uint32_t cb = (ptype == SCE_GXM_PARAMETER_TYPE_F16 || ptype == SCE_GXM_PARAMETER_TYPE_U16 ||
                                     ptype == SCE_GXM_PARAMETER_TYPE_S16) ? 2u
                                    : (ptype == SCE_GXM_PARAMETER_TYPE_U8 || ptype == SCE_GXM_PARAMETER_TYPE_S8) ? 1u
                                    : 4u;
                if (!gxm::clamp_default_uniform(sceGxmProgramParameterGetResourceIndex(param), cb,
                                                sceGxmProgramParameterGetComponentCount(param),
                                                std::max(1u, sceGxmProgramParameterGetArraySize(param)),
                                                default_uniform_bytes).in_bounds)
                    continue;
            }
            const char* name = sceGxmProgramParameterGetName(param);
            if (!name || !*name) result.reset();
            else if (matches(name)) return true;
        }
        return result;
    }
    std::vector<Attribute> attributes;
    uint32_t used_tex_mask = 0;
    uint32_t used_smp_mask = 0;
    uint64_t tex_layout_sig = 0;
    bool tex_fast_eligible = true;
    unsigned default_uniform_bytes = 0;
    uint32_t uniform_slot_mask = 0;
    uint8_t used_slots[kSlots]{};
    uint8_t used_slot_count = 0;
    bool ub_use_zero_gaps = false;
    bool ub_direct_uncached_ok = false;
    // Cached packed default uniform buffers (32-entry ring) for fragment programs whose layout
    // needs zero-gap fills, F16 conversion, or multi-piece copies so alternating materials with
    // unchanged constant slots copy in one memcpy.
    bool ub_pack_cache_eligible = false;
    std::unique_ptr<gxm::UbPackCache> ub_pack_cache;

    // Lazy per-program patch caches (allocated only for drawn programs) so multi-shader frames
    // don't thrash a small global cache when switching shaders, layouts, or blend states.
    using VpCache = gxm::VertexProgramCache<SceGxmVertexProgram>;
    std::unique_ptr<VpCache> vp_cache;
    // Optional rigid-only companion VS (no u_SkinBonesScaled / BLEND* attributes) for non-skinned draws.
    std::unique_ptr<Program> rigid_vs;
    struct FpCache {
        static constexpr int kCap = 8;
        struct Entry {
            bool valid = false;
            uint64_t vs_serial = 0;
            uint64_t blend_key = 0;
            SceGxmFragmentProgram* fp = nullptr;
        };
        uint64_t epoch = 0;
        Entry entries[kCap]{};
        uint8_t last = 0;
        uint8_t next = 0;
        bool tried_alpha = false, logged_alpha = false;
        // Released with the base PS, before release_program walks the patch maps. The replay's own
        // registration and patched variants go through the same fence-delayed retirement as any PS.
        bool tried_grid = false, tried_grid_base = false;
        std::unique_ptr<Program> sprite_grid;
        std::unique_ptr<Program> sprite_grid_base;
        std::unique_ptr<Program> sprite_alpha;
    };
    FpCache::Entry last_fp[2]{};
    uint64_t last_fp_epoch = 0;
    std::unique_ptr<FpCache> fp_cache;
};

Semantic semantic_of(SceGxmParameterSemantic s) {
    switch (s) {
        case SCE_GXM_PARAMETER_SEMANTIC_POSITION: return Semantic::Position;
        case SCE_GXM_PARAMETER_SEMANTIC_NORMAL: return Semantic::Normal;
        case SCE_GXM_PARAMETER_SEMANTIC_TANGENT: return Semantic::Tangent;
        case SCE_GXM_PARAMETER_SEMANTIC_COLOR: case SCE_GXM_PARAMETER_SEMANTIC_DIFFUSE: return Semantic::Color;
        case SCE_GXM_PARAMETER_SEMANTIC_TEXCOORD: return Semantic::TexCoord;
        case SCE_GXM_PARAMETER_SEMANTIC_BLENDWEIGHT: return Semantic::BlendWeight;
        case SCE_GXM_PARAMETER_SEMANTIC_BLENDINDICES: return Semantic::BlendIndices;
        default: return Semantic::Other;
    }
}

bool texture_format(Format f, SceGxmTextureFormat& out) {
    switch (f) {
        case Format::RGBA8: case Format::RGBA8_SRGB: out = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR; return true;
        case Format::RGBX8: out = SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1BGR; return true;
        case Format::BGRA8: case Format::BGRA8_SRGB: out = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ARGB; return true;
        // GXM has no 001R swizzle, so R8 samples as (r, 1, 1, 1) via U8_111R rather than D3D11's (r, 0, 0, 1);
        // shaders reading only .r/.a match D3D11, while .g/.b will read 1 instead of 0.
        case Format::R8: out = SCE_GXM_TEXTURE_FORMAT_U8_111R; return true;
        case Format::A8: out = SCE_GXM_TEXTURE_FORMAT_U8_R000; return true;
        case Format::RG8: out = SCE_GXM_TEXTURE_FORMAT_U8U8_00GR; return true;
        case Format::R16F: out = SCE_GXM_TEXTURE_FORMAT_F16_111R; return true;
        case Format::RG16F: out = SCE_GXM_TEXTURE_FORMAT_F16F16_00GR; return true;
        case Format::RGBA16F: out = SCE_GXM_TEXTURE_FORMAT_F16F16F16F16_ABGR; return true;
        case Format::R32F: out = SCE_GXM_TEXTURE_FORMAT_F32_111R; return true;
        case Format::RG32F: out = SCE_GXM_TEXTURE_FORMAT_F32F32_00GR; return true;
        case Format::RGBA4: out = SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ABGR; return true;
        case Format::P4: out = SCE_GXM_TEXTURE_FORMAT_P4_ABGR; return true;
        case Format::P8: out = SCE_GXM_TEXTURE_FORMAT_P8_ABGR; return true;
        case Format::BC1: out = SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR; return true;
        case Format::BC3: out = SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR; return true;
        case Format::BC4: out = SCE_GXM_TEXTURE_FORMAT_UBC4_000R; return true;
        case Format::BC5: out = SCE_GXM_TEXTURE_FORMAT_UBC5_00GR; return true;
        default: return false;  // RGBA32F, BC7 and depth formats: no GXM texture format
    }
}

SceGxmAttributeFormat attribute_format(AttribFormat f, bool& ok) {
    ok = true;
    switch (f) {
        case AttribFormat::Float32: return SCE_GXM_ATTRIBUTE_FORMAT_F32;
        case AttribFormat::Float16: return SCE_GXM_ATTRIBUTE_FORMAT_F16;
        case AttribFormat::UNorm8: return SCE_GXM_ATTRIBUTE_FORMAT_U8N;
        case AttribFormat::SNorm8: return SCE_GXM_ATTRIBUTE_FORMAT_S8N;
        case AttribFormat::UNorm16: return SCE_GXM_ATTRIBUTE_FORMAT_U16N;
        case AttribFormat::SNorm16: return SCE_GXM_ATTRIBUTE_FORMAT_S16N;
        case AttribFormat::UInt8: return SCE_GXM_ATTRIBUTE_FORMAT_U8;
        case AttribFormat::SInt8: return SCE_GXM_ATTRIBUTE_FORMAT_S8;
        case AttribFormat::UInt16: return SCE_GXM_ATTRIBUTE_FORMAT_U16;
        case AttribFormat::SInt16: return SCE_GXM_ATTRIBUTE_FORMAT_S16;
        default: ok = false; return SCE_GXM_ATTRIBUTE_FORMAT_F32;  // 32-bit integers: none in GXM
    }
}

SceGxmBlendFactor blend_factor(uint8_t m) {
    switch (m) {
        case 0: return SCE_GXM_BLEND_FACTOR_ZERO;
        case 1: return SCE_GXM_BLEND_FACTOR_ONE;
        case 2: return SCE_GXM_BLEND_FACTOR_DST_COLOR;
        case 3: return SCE_GXM_BLEND_FACTOR_SRC_COLOR;
        case 4: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 5: return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
        case 6: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 7: return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
        case 8: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9: return SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 10: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        default: return SCE_GXM_BLEND_FACTOR_ONE;
    }
}

SceGxmBlendFunc blend_func(uint8_t op) {
    switch (op) {
        case 1: return SCE_GXM_BLEND_FUNC_SUBTRACT;
        case 2: return SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
        case 3: return SCE_GXM_BLEND_FUNC_MIN;
        case 4: return SCE_GXM_BLEND_FUNC_MAX;
        default: return SCE_GXM_BLEND_FUNC_ADD;
    }
}

SceGxmDepthFunc depth_func(uint8_t f) {
    switch (f) {
        case 1: return SCE_GXM_DEPTH_FUNC_NEVER;
        case 2: return SCE_GXM_DEPTH_FUNC_LESS;
        case 3: return SCE_GXM_DEPTH_FUNC_EQUAL;
        case 4: return SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
        case 5: return SCE_GXM_DEPTH_FUNC_GREATER;
        case 6: return SCE_GXM_DEPTH_FUNC_NOT_EQUAL;
        case 7: return SCE_GXM_DEPTH_FUNC_GREATER_EQUAL;
        default: return SCE_GXM_DEPTH_FUNC_ALWAYS;  // 0 Disabled, 8 Always
    }
}

// Whether a draw's result depends on the stencil it finds: a test other than Always, or an op that reads the old
// value (IncrSat 3 .. DecrWrap 7). Replace or Zero under Always doesn't.
bool stencil_reads(const StencilState& st) {
    if (!st.enabled) return false;
    auto face = [](const StencilFace& f) {
        auto reads = [](uint8_t op) { return op >= 3 && op <= 7; };
        return (f.comp != 0 && f.comp != 8) || reads(f.fail) || reads(f.zfail) || reads(f.pass);
    };
    return face(st.front) || face(st.back);
}

// Whether a draw can modify the stencil buffer (enabled, non-zero write mask, and at least one non-Keep op).
bool stencil_writes(const StencilState& st) {
    if (!st.enabled || st.write_mask == 0) return false;
    auto face = [](const StencilFace& f) { return f.pass != 0 || f.fail != 0 || f.zfail != 0; };
    return face(st.front) || face(st.back);
}

// Unity's CompareFunction (1 Never .. 8 Always, 0 Disabled: always) is GXM's stencil function order.
SceGxmStencilFunc stencil_func(uint8_t f) {
    if (f < 1 || f > 8) return SCE_GXM_STENCIL_FUNC_ALWAYS;
    return SceGxmStencilFunc(uint32_t(f - 1) << 25);
}

// Unity's StencilOp (0 Keep, 1 Zero, 2 Replace, 3 IncrSat, 4 DecrSat, 5 Invert, 6 IncrWrap, 7 DecrWrap) has GXM's
// values: SCE_GXM_STENCIL_OP_INCR and _DECR saturate, _INCR_WRAP and _DECR_WRAP wrap.
SceGxmStencilOp stencil_op(uint8_t op) { return op <= 7 ? SceGxmStencilOp(op) : SCE_GXM_STENCIL_OP_KEEP; }

bool same_stencil_face(const StencilFace& a, const StencilFace& b) {
    return a.comp == b.comp && a.pass == b.pass && a.fail == b.fail && a.zfail == b.zfail;
}

SceGxmTextureAddrMode addr_mode(Wrap w) {
    switch (w) {
        case Wrap::Repeat: return SCE_GXM_TEXTURE_ADDR_REPEAT;
        case Wrap::Clamp: return SCE_GXM_TEXTURE_ADDR_CLAMP;
        case Wrap::Mirror: return SCE_GXM_TEXTURE_ADDR_MIRROR;
        case Wrap::MirrorOnce: return SCE_GXM_TEXTURE_ADDR_MIRROR_CLAMP;
    }
    return SCE_GXM_TEXTURE_ADDR_CLAMP;
}

bool is_pow2(int v) { return v > 0 && (v & (v - 1)) == 0; }

// How a texture's memory image goes into device memory (upload_device_image): the DMA engine (sceDmacMemcpy; memcpy
// if it refuses), or RADICAL_GXM_IMAGE_COPY=memcpy or clib (sceClibMemcpy). Copy rates on a console
// (RADICAL_GXM_COPY_BENCH=1) are in docs/vita-engine.md.
enum class CopyMethod { Memcpy, Clib, Dmac };
CopyMethod copy_method() {
    static const CopyMethod m = [] {
        const char* v = std::getenv("RADICAL_GXM_IMAGE_COPY");
        if (v && std::strcmp(v, "clib") == 0) return CopyMethod::Clib;
        if (v && std::strcmp(v, "memcpy") == 0) return CopyMethod::Memcpy;
        return CopyMethod::Dmac;
    }();
    return m;
}

void copy_to_device(uint8_t* dst, const uint8_t* src, size_t n) {
    switch (copy_method()) {
        case CopyMethod::Clib:
            sceClibMemcpy(dst, src, SceSize(n));
            return;
        case CopyMethod::Dmac:
            if (n >= 8192 && sceDmacMemcpy(dst, src, SceSize(n)) >= 0) return;
            break;
        case CopyMethod::Memcpy:
            break;
    }
    std::memcpy(dst, src, n);
}

// Clear shaders live in shader_cache.cpp (gxm::kClearVertexCg / kClearFragmentCg) so build-time AOT
// pre-compilation exports the exact same source and cache key.

struct DisplayData {
    void* address;
    int vsync;
};

// What reached the screen (gxm::take_display_figures): the display queue's callback notes, for each flip, the vblank
// its buffer latched at and how many vblanks the buffer before it stayed on screen. Only the callback's thread
// writes the ring and the head; the main thread reads entries up to the head (acquire) and keeps its own tail.
struct FlipRecord {
    uint32_t interval;  // vblanks the previous flip was shown for (0 for the run's first flip)
    uint32_t expected;  // vblanks a flip is meant to show for: the present's vsync, at least 1
};
constexpr uint32_t kFlipRing = 256;
FlipRecord g_flip_ring[kFlipRing];
std::atomic<uint32_t> g_flip_head{0};
uint32_t g_flip_last_vblank = 0;  // the callback's thread only
bool g_flip_any = false;          // the callback's thread only
uint32_t g_flip_tail = 0;         // the main thread only

void note_flip(uint32_t latched, int vsync) {
    const uint32_t expected = uint32_t(std::max(1, vsync));
    const uint32_t interval = g_flip_any ? latched - g_flip_last_vblank : 0;
    g_flip_last_vblank = latched;
    g_flip_any = true;
    const uint32_t head = g_flip_head.load(std::memory_order_relaxed);
    g_flip_ring[head % kFlipRing] = {interval, expected};
    g_flip_head.store(head + 1, std::memory_order_release);
}

SceDisplayFrameBuf frame_buf(void* base, int stride, int width, int height) {
    SceDisplayFrameBuf fb;
    std::memset(&fb, 0, sizeof fb);
    fb.size = sizeof fb;
    fb.base = base;
    fb.pitch = unsigned(stride);
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width = unsigned(width);
    fb.height = unsigned(height);
    return fb;
}

void display_callback(const void* data) {
    const auto* d = static_cast<const DisplayData*>(data);
    const SceDisplayFrameBuf fb = frame_buf(d->address, kDisplayStride, kDisplayWidth, kDisplayHeight);
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    // GXM hands the previous buffer back for rendering when this returns, so it must not
    // return before the new buffer has latched, even without pacing: else a fast present
    // renders into the buffer still being scanned out.
    if (d->vsync > 0) sceDisplayWaitVblankStartMulti(unsigned(d->vsync));
    else sceDisplayWaitSetFrameBuf();
    // Both waits return at the start of a vblank: the one the buffer latched at (WaitSetFrameBuf, and a wait of one
    // vblank), or the vsync-th from now, vsync - 1 after it latched.
    note_flip(uint32_t(sceDisplayGetVcount()) - uint32_t(std::max(0, d->vsync - 1)), d->vsync);
}

void* patcher_alloc(void*, unsigned int size) { return std::malloc(size); }
void patcher_free(void*, void* p) { std::free(p); }

double g_gpu_wait = 0;
double g_frame_gpu_wait = 0;  // the same waits, for take_frame_figures
double g_clear_seconds = 0;   // create_buffer's clearing of new buffers (uncached memory), this frame
void add_gpu_wait(double seconds) {
    g_gpu_wait += seconds;
    if (!profile::excluding()) g_frame_gpu_wait += seconds;  // the frame's column: as its work, less test tooling
}

class GxmDevice : public Device {
public:
    bool supports_uniform_buffers() const override { return true; }
    bool init(void (*clear_failed)(Device*));
    // Before any scenes or queued flips, the CPU owns the display ring. Wait for the new
    // front buffer to latch before handing back the previous one, including the last boot frame.
    void present_boot_frame(const uint32_t* pixels) {
        static_assert(kDisplayStride == kDisplayWidth);
        std::memcpy(display_data_[back_], pixels, kDisplayWidth * kDisplayHeight * sizeof(uint32_t));
        DisplayData frame{display_data_[back_], 1};
        display_callback(&frame);
        front_ = back_;
        back_ = (back_ + 1) % kDisplayBuffers;
    }
    ~GxmDevice() override { shutdown(); }

    std::unique_ptr<Texture> create_texture(const TextureDesc& desc, const void* data, size_t pitch) override;
    std::unique_ptr<Texture> create_cubemap(const TextureDesc& desc, const CubeReader& read) override;
    void update_texture(Texture* t, int mip, const void* data, size_t pitch) override;
    void generate_mips(Texture* t) override;
    DeviceImageFn device_image_fn() const override { return &device_image; }
    bool accepts_device_image_input(DeviceImageInput input) const override {
        return input == DeviceImageInput::GxmSwizzled;
    }
    bool upload_device_image(Texture* t, const DeviceImage& image) override;
    std::unique_ptr<DeviceImage> alloc_texture_decode_scratch(size_t bytes) override;
    static std::unique_ptr<DeviceImage> device_image(const TextureDesc& d, const uint8_t* chain, size_t chain_bytes,
                                                     DeviceImageInput input);
    void copy_bench();  // RADICAL_GXM_COPY_BENCH=1: CPU and DMA copy rates into device memory, logged at init
    void mark_written(GxmTexture* t, int mip);
    std::unique_ptr<Buffer> create_buffer(BufferKind kind, size_t size, const void* data, BufferUsage usage) override;
    bool update_buffer(Buffer* b, const void* data, size_t size) override;
    uint8_t* map_ring_write(Buffer* buf, size_t offset, size_t size) override;
    void unmap_ring_write(Buffer* buf, size_t size) override;
    bool write_buffer(Buffer* b, size_t offset, const void* data, size_t size) override;
    uint64_t insert_fence() override;
    bool fence_done(uint64_t fence) override;
    bool wait_fence(uint64_t fence) override;
    uint64_t release_fence(Texture* t) override;
    bool fence_waitable(uint64_t fence) override { return fence_done(fence) || fence <= ended_scenes_; }
    uint64_t texture_fence(const Texture* t) override { return t ? static_cast<const GxmTexture*>(t)->last_use : 0; }
    size_t texture_memory_for(const TextureDesc& d) override;
    static constexpr int kMaxSide = 4096;  // SCE_GXM_MAX_TEXTURE_DIMENSION
    int max_texture_side() const override { return kMaxSide; }
    int max_cubemap_side(Format f) const override {
        // A 1024x1024 RGBA8 mipmapped cubemap is 32 MiB (6 * 5.33 MiB), exceeding a third of Vita's
        // usable CDRAM and forcing an LPDDR spill. Cap uncompressed cubemaps at 256 (~2.0 MiB) and
        // block-compressed cubemaps at 512 (~1.0-2.0 MiB) unless overridden.
        static const int env_cap = [] {
            if (const char* v = std::getenv("RADICAL_VITA_CUBEMAP_MAX_SIZE"); v && *v) {
                const int n = std::atoi(v);
                if (n >= 32 && n <= kMaxSide) return n;
            }
            return 0;
        }();
        if (env_cap > 0) return env_cap;
        return is_block(f) ? 512 : 256;
    }
    bool texture_supported(const TextureDesc& d) const override {
        SceGxmTextureFormat tf;
        if (is_depth(d.format)) return d.render_target;
        if (!texture_format(d.format, tf)) return false;
        if (is_paletted(d.format))
            return !d.render_target && d.mips == 1 && d.width > 0 && d.height > 0 && d.width <= kMaxSide &&
                   d.height <= kMaxSide;
        return !is_block(d.format) || d.render_target || (is_pow2(std::max(1, d.width)) && is_pow2(std::max(1, d.height)));
    }
    size_t texture_memory(const Texture* t) override;
    bool texture_in_fast_memory(const Texture* t) const override {
        const auto* g = static_cast<const GxmTexture*>(t);
        return !g || g->mem.heap == 0;
    }
    bool texture_ever_used(const Texture* t) const override {
        const auto* g = static_cast<const GxmTexture*>(t);
        return g && g->ever_used;
    }
    bool texture_bound(const Texture* t) override;
    std::unique_ptr<Program> create_program(Stage stage, const void* blob, size_t size, const ProgramLayout* layout) override;
    void attach_rigid_vertex_program(Program* skinned_vs, std::unique_ptr<Program> rigid_vs) override;
    static bool is_unorm8_rgba_target(Format f) {
        return f == Format::RGBA8 || f == Format::RGBA8_SRGB || f == Format::RGBX8;
    }
    bool target_has_unorm8_alpha() const {
        if (scene_color_ != color_ || scene_depth_ != depth_) return false;
        if (!scene_color_) return !scene_depth_;
        return is_unorm8_rgba_target(scene_color_->desc.format);
    }
    bool target_opaque(const Viewport& v) const override {
        return track_alpha_ && in_scene_ && !lost_ && !color_pending_ && target_has_unorm8_alpha() &&
               opaque_.covers(viewport_, v);
    }
    int sprite_grid_spacing() const override { return grid_spacing_; }
    Program* sprite_grid_program(Program*, Program*, const ProgramLayout&, const BlendState&) override;
    Program* sprite_grid_base_program(Program*, Program*, const ProgramLayout&, const BlendState&) override;
    std::unique_ptr<Texture> sprite_grid_texture(int, int, const uint8_t*) override;
    std::unique_ptr<Texture> sprite_grid_texture_versioned(int, int, const uint8_t*, uint64_t) override;
    Program* sprite_alpha_program(Program* vs, Program* base, const ProgramLayout& layout,
                                  const BlendState& blend) override;

    void set_render_target(Texture* color, Texture* depth) override;
    Texture* backbuffer_depth() override { return display_depth_tex_.is_depth_target ? &display_depth_tex_ : nullptr; }
    Texture* snapshot_depth(Texture* depth) override;
    void target_size(int& width, int& height) const override;
    void set_viewport(const Viewport& v) override;
    void set_scissor(const Viewport& v) override;
    void clear(bool color, const float rgba[4], bool depth, float z, bool stencil, uint8_t s) override;
    void discard_depth_stencil(Texture* depth) override;
    void retain_depth(Texture* depth) override;
    uint64_t stencil_discard_epoch() const override { return stencil_discard_epoch_; }
    void set_constants(Stage stage, int slot, const void* data, size_t size) override;
    void set_constants_versioned(Stage stage, int slot, const void* data, size_t size,
                                 uint64_t content_version) override;
    void set_constants_borrowed(Stage stage, int slot, const void* data, size_t size,
                                uint64_t content_version) override;
    void set_constants_borrowed_batch(const BorrowedCB* cbs, size_t count) override;
    void set_texture(Stage stage, int slot, Texture* t) override;
    void set_sampler(Stage stage, int slot, const Sampler& s) override;
    void set_texture_and_sampler(Stage stage, int tex_slot, Texture* t, int smp_slot, const Sampler& s) override;
    void set_textures_and_samplers_batch(const BoundTexture* items, size_t count) override;
    bool supports_instancing() const override { return true; }
    void draw(const DrawCall& call) override;
    bool draw_indexed_ranges(const DrawCall& call, const DrawIndexRange* ranges, size_t range_count) override;
    bool draw_checked(const DrawCall& call) override {
        const uint64_t before = counters().draws;
        draw(call);
        return counters().draws > before;
    }

    void backbuffer_size(int& width, int& height) const override {
        width = kDisplayWidth;
        height = kDisplayHeight;
    }
    void resize(int, int) override {}
    void present(int vsync) override;
    bool pump_events() override { return true; }
    bool read_pixels(Texture* t, int x, int y, int width, int height, std::vector<uint8_t>& rgba) override;
    void copy_texture(Texture* src, Texture* dst) override;

    bool gpu_profiling() const override { return gpu_profile_enabled_; }
    bool gpu_timings_are_cpu_submit() const override { return !gpu_profile_sync_; }
    void gpu_frame_begin(int frame) override;
    void gpu_stage_begin(GpuStage stage) override;
    void gpu_stage_end(GpuStage stage) override;
    void gpu_set_pass_label(const char* label) override;
    void gpu_frame_end() override;
    void gpu_collect_timings(std::vector<GpuFrameTiming>& out, bool flush = false) override;

    // Called when a texture or buffer goes away: its memory is freed once no draw reads it.
    void retire(Allocation a, uint64_t scene);
    void free_now(Allocation a);
    void forget(GxmTexture* t);  // a texture going away: unbound everywhere
    void release_program(GxmProgram* p);  // a program going away: its variants, then itself
    gxm::MemoryStats stats() const;
    void log_heap_layout(const char* when) const;
    void limit_cdram(size_t free_bytes) {
        if (heaps_[0]) heaps_[0]->set_limit(free_bytes ? heaps_[0]->stats().used + free_bytes : 0);
    }
    bool finish_for_tests() { return finish(); }
    void* context_for_tests() { return ctx_; }
    void forget_state_for_tests() { reset_scene_state_cache(); }
    const void* bound_vertex_program_for_tests() const { return state_cache_.vp; }
    const void* bound_fragment_program_for_tests() const { return state_cache_.fp; }
    int depth_heap_ = 1;  // where depth/stencil targets go: 0 CDRAM, 1 LPDDR (gxm::set_depth_memory_for_tests)
    size_t prewarm_cdram(size_t target_bytes) { return heaps_[0] ? heaps_[0]->prewarm(target_bytes) : 0; }
    size_t prewarm_lpddr(size_t target_bytes);
    void collect_retired_now() { collect_retired(); }
    static constexpr size_t kCdramGranule = 256 * 1024;
    // Shared CDRAM floors reserved for live gameplay textures, render targets, and fonts
    // (defined in gxm_memory.h so device_gxm.cpp and gxm_memory_test stay in sync).
    static constexpr size_t kPrewarmMinUsableCdramActive = gxm::kPrewarmMinUsableCdramActive;
    static constexpr size_t kPrewarmMinUsableCdramInactive = gxm::kPrewarmMinUsableCdramInactive;
    // Two-tier proactive CDRAM headroom reclamation:
    //   - Tier 1 (16 MiB soft floor): reclaims zero-reupload-risk resources (never-drawn prewarmed
    //     textures + idle pooled temporary RTs) before growing below 16 MiB kernel CDRAM free.
    //   - Tier 2 (6 MiB emergency floor): invokes full reclaim (including texture-pack pages and
    //     cold-LRU textures) only if growing would drop kernel CDRAM below 6 MiB, avoiding 0 MiB
    //     free / LPDDR spill without thrashing legitimate 64-80 MiB working sets.
    static constexpr size_t kDefaultCdramHeadroom = kCdramBlock;          // 16 MiB
    static constexpr size_t kDefaultCdramEmergencyHeadroom = size_t(6) << 20;  // 6 MiB
    static constexpr size_t kProactiveReclaimMinBytes = size_t(4) << 20;
    static constexpr size_t kProactiveReclaimMaxAttempts = 4;
    static constexpr uint64_t kProactiveReclaimCooldownFrames = 60;
    static constexpr uint64_t kTrimEmptyBlockIdleFrames = 180;

    size_t prewarm_texture_working_set(size_t additional_bytes) override {
        if (!heaps_[0]) return 0;
        cdram_reclaim_state_.reset_cooldown();
        const gxm::HeapStats st = heaps_[0]->stats();
        const gxm::FreeMemory fm = gxm::free_memory();
        if (fm.cdram_for_textures <= kPrewarmMinUsableCdramActive) return st.reserved;
        const size_t max_add = fm.cdram_for_textures - kPrewarmMinUsableCdramActive;
        const size_t capped_add = std::min(additional_bytes, max_add);
        const size_t need = st.used + capped_add;
        const size_t target =
            gxm::prewarm_target(need, st.reserved, fm.kernel_cdram, kPrewarmMinUsableCdramActive, kCdramBlock);
        if (target <= st.reserved) return st.reserved;
        return heaps_[0]->prewarm(target);
    }
    void reserve_texture_uploads(uint64_t total_bytes, size_t largest_bytes) override {
        if (lost_ || !heaps_[0]) return;
        cdram_reclaim_state_.reset_cooldown();
        if (!total_bytes) {
            heaps_[0]->drop_upload_reserve();
            return;
        }
        if (lpddr_tex_bytes_) return;
        const gxm::FreeMemory fm = gxm::free_memory();
        const bool made = heaps_[0]->reserve_upload_block(total_bytes, largest_bytes, fm.kernel_cdram);
        RLOG("gxm", "upload reserve: %zu KiB listed, %zu KiB largest, %zu KiB heap and %zu KiB kernel free before, "
             "added %d block", size_t(total_bytes >> 10), largest_bytes >> 10, fm.heap_cdram >> 10, fm.kernel_cdram >> 10,
             int(made));
    }
    bool can_prewarm_textures(size_t next_bytes = 0, bool speculative_inactive = false) const override {
        if (!heaps_[0]) return false;
        const size_t min_free =
            speculative_inactive ? kPrewarmMinUsableCdramInactive : kPrewarmMinUsableCdramActive;
        const gxm::FreeMemory fm = gxm::free_memory();
        const bool fits_existing = next_bytes == 0 || heaps_[0]->can_fit_shared(next_bytes, 256);
        return gxm::can_prewarm_cdram(next_bytes, fm.heap_cdram, fm.kernel_cdram, fits_existing, min_free,
                                      kCdramBlock, kCdramGranule);
    }

private:
    Allocation alloc(int heap, size_t size, size_t align, bool fallback, AllocKind kind, bool allow_reclaim = true);
    // CDRAM; LPDDR when CDRAM is full, unless the texture is fast_memory_only.
    Allocation alloc_texture_memory(size_t size, size_t align, bool fast_only, bool no_reclaim = false) {
        return alloc(0, size, align, !fast_only, AllocKind::Texture, !no_reclaim);
    }
    size_t query_kernel_cdram_free() const;
    size_t query_kernel_user_free() const;
    void collect_retired();
    void* fixed_alloc(SceKernelMemBlockType type, size_t size);
    void* usse_alloc(bool vertex, size_t size, unsigned& offset);
    void shutdown();  // everything init made, in reverse order (also after a failed init)
    void lose(const char* why);
    uint64_t current_fence() const { return in_scene_ ? scene_number_ : ended_scenes_; }
    SceGxmRenderTarget* render_target(int w, int h);
    void bind(GxmTexture* color, GxmTexture* depth);  // the target, viewport untouched
    void begin_scene(bool readback_sync = false);
    bool end_scene();
    bool finish();  // ends the scene and waits for the GPU; false if it didn't finish
    void apply_viewport();
    // The stencil state of the next draws (gfx::StencilState; null: off). Off, or on a scene whose depth surface has
    // no stencil, the test passes and nothing is written, as D3D11 does with no stencil target. The faces are set
    // two-sided only when they differ. zfunc, zwrite, the bias and mode are the front's, for the back face then.
    void set_stencil(const StencilState* s, bool front_ccw, SceGxmDepthFunc zfunc, bool zwrite, int bias_factor,
                     int bias_units, SceGxmPolygonMode mode);
    uint8_t* transient(size_t size);
    bool prepare_secondary(const DrawCall& call, GxmProgram* vs, GxmProgram* ps, bool& identity_skin);
    RADICAL_GXM_COLD_NOINLINE bool prepare_secondary_slow(const DrawCall& call, GxmProgram* vs, GxmProgram* ps,
                                                          bool& identity_skin);
    RADICAL_GXM_COLD_NOINLINE bool upload_secondary_camera(gxm::SecondaryUpload& upload, size_t declared_bytes);
    RADICAL_GXM_COLD_NOINLINE const void* expand_line_strip(const void* indices, bool index32, uint32_t& count);
    RADICAL_GXM_COLD_NOINLINE bool apply_uniform_fallbacks(uint8_t* dst, int stage,
                                                           const std::vector<GxmProgram::Uniform>& list);
    RADICAL_GXM_COLD_NOINLINE const GxmProgram::CrossPlan& resolve_cross_plan(GxmProgram* v, const GxmProgram* f);
    RADICAL_GXM_COLD_NOINLINE bool pack_uniforms_slow(int s, const GxmProgram* p, void* gpu_dst, bool dst_is_cached,
                                                      const GxmProgram::CrossPlan* cross_plan,
                                                      bool direct_stream_failed);
    RADICAL_GXM_COLD_NOINLINE void log_draw_error(const char* kind, int stage, unsigned index, int rc);
    RADICAL_GXM_COLD_NOINLINE void record_scene_prof_draw(const GxmProgram* ps, const PipelineState& st,
                                                          const BlendState& blend, SceGxmPrimitiveType prim,
                                                          uint32_t total);
    gxm::SecondaryUpload secondary_[2][gxm::kSecondarySlots];
    SceGxmVertexProgram* vertex_program(GxmProgram* vs, const DrawCall& c, bool index32, bool identity_skin,
                                        uint8_t (&fallback_stream_of)[17], const uint8_t*& out_stream_of,
                                        uint8_t& out_stream_count,
                                        const GxmProgram::VpCache::Entry** out_entry = nullptr);
    SceGxmFragmentProgram* fragment_program(GxmProgram* ps, const GxmProgram* vs, const BlendState& b);
    bool make_internal_programs();
    bool probe_vita3k_readback_sync();
    std::unique_ptr<GxmProgram> internal_program(Stage stage, const char* source);

    bool gxm_up_ = false;
    bool lost_ = false;
    void* context_host_mem_ = nullptr;
    SceGxmContext* ctx_ = nullptr;
    SceGxmShaderPatcher* patcher_ = nullptr;
    struct FixedBlock {
        SceUID uid;
        void* base;
        int usse;  // 0 plain, 1 vertex USSE, 2 fragment USSE
    };
    std::vector<FixedBlock> fixed_blocks_;
    uint64_t next_program_serial_ = 1;
    // Patched programs and registrations whose program went away: released once no scene in
    // flight can use them.
    struct ProgramRelease {
        uint64_t fence;
        std::vector<SceGxmVertexProgram*> vertex;
        std::vector<SceGxmFragmentProgram*> fragment;
        SceGxmShaderPatcherId id;
        std::vector<uint8_t> blob;  // the GXP stays alive while its registration does
    };
    std::deque<ProgramRelease> program_releases_;
    void release_programs(ProgramRelease& r);
    Heap* heaps_[2] = {nullptr, nullptr};
    std::map<RenderTargetKey, SceGxmRenderTarget*> targets_;

    // Display.
    void* display_data_[kDisplayBuffers] = {};
    SceGxmColorSurface display_surface_[kDisplayBuffers];
    SceGxmSyncObject* display_sync_[kDisplayBuffers] = {};
    void* display_depth_data_ = nullptr;
    GxmTexture display_depth_tex_;  // wraps the back buffer's S8D24 surface so passes can share or sample it
    int back_ = 0, front_ = 0;
    bool back_drawn_ = false;  // a scene drew into the back buffer since the last present
    size_t fixed_bytes_ = 0;

    // Current target and scene.
    GxmTexture* color_ = nullptr;
    GxmTexture* depth_ = nullptr;
    bool in_scene_ = false;
    GxmTexture* scene_color_ = nullptr;
    GxmTexture* scene_depth_ = nullptr;
    // The scene's depth surface's record; null when the scene has no depth surface.
    SurfaceKeep* scene_keep_ = nullptr;
    bool scene_stencil_ = false;  // the scene's depth surface has stencil bits
    bool scene_stores_ = false;   // the scene stores its depth and stencil at its end
    bool scene_loads_ = false;    // the scene force-loaded its depth and stencil at its start
    // The record of the bound targets' depth surface (null: none), that surface, whether it has stencil bits,
    // and pointers to the mirrored GXM force-store/force-load mode flags.
    SurfaceKeep* bound_keep(SceGxmDepthStencilSurface** surface = nullptr, bool* stencil = nullptr,
                            bool** hw_store = nullptr, bool** hw_load = nullptr);
    // Before a draw or clear that writes stencil on the bound targets: their surface's scenes store from now on.
    void keep_stencil();
    // A draw tests depth or stencil on the scene's surface. If a split dropped what it tests, it is counted and
    // logged, and the surface keeps both from its next scene on.
    void check_lost(bool tests_depth, bool tests_stencil);
    size_t stencil_state_calls_ = 0, kept_scenes_ = 0, loaded_scenes_ = 0, dropped_scenes_ = 0, lost_tests_ = 0;
    uint64_t stencil_discard_epoch_ = 0;
    // Clears without a triangle (RADICAL_GXM_LAZY_CLEARS=1; off by default until the console probes have run it): a
    // depth/stencil clear to the background
    // waits for the first draw that tests or writes it (gxm_surface_keep.h, defer_background_clear), and a full-target
    // colour clear of a target that already holds that colour, with nothing drawn into it since, is skipped. With no
    // draw, a pass that only clears makes no scene at all.
    bool lazy_clears_ = false;
    // Whether rendered surfaces require Vita3K's touch + empty-scenes + delay readback sync
    // (auto-probed at init; override via RADICAL_GXM_READBACK_SYNC). Off on real PS Vita hardware.
    bool vita3k_readback_sync_ = false;
    // RADICAL_GXM_SKIP_DRAWS=<part>[,<part>...]: diagnostic. Draws whose fragment program's name (`<shader>#<pass>`)
    // contains a part aren't submitted, so a GPU profile can tell what those draws cost. Wrong pictures, by design.
    std::vector<std::string> skip_draws_;
    uint64_t skipped_draws_ = 0;
    // The internal clear quad over the viewport (fp: clear_fp_color_ or clear_fp_depth_), with depth z and stencil s
    // written where asked. False when it wasn't submitted.
    bool clear_quad(SceGxmFragmentProgram* fp, bool write_depth, bool write_stencil, float z, uint8_t s,
                    const float rgba[4]);
    // clear_quad over the whole of the open scene's target, whatever the viewport and scissor (restored after).
    bool scene_quad(SceGxmFragmentProgram* fp, bool write_depth, bool write_stencil, const float rgba[4]);
    // Draws the scene surface's pending background clear (gxm_surface_keep.h) before a draw that needs it.
    void draw_pending_clear();
    gxm::OpaqueViewport opaque_;
    gxm::BackbufferClear back_clear_;
    bool track_alpha_ = false;
    int grid_spacing_ = 0;
    // A full-target colour clear of the open scene's target not drawn yet (lazy clears): a later full clear replaces
    // it, and the scene's first draw, a partial colour clear or the scene's end draws it first.
    bool color_pending_ = false;
    float pending_rgba_[4] = {};
    void draw_pending_color();
    size_t scene_draws_ = 0, scene_clears_ = 0;  // the open scene's draws and clear triangles
    // Ended scenes that held clears and no draw; depth/stencil clears deferred, of those drawn later; colour clears
    // skipped because the target already held that colour.
    size_t clear_only_scenes_ = 0, deferred_clears_ = 0, deferred_drawn_ = 0, repeat_clears_skipped_ = 0;
    size_t replaced_clears_ = 0;  // full colour clears that a later full clear replaced before anything drew
    // The context may hold stencil state other than "always pass, keep" or two-sided mode: draws without stencil set
    // it back first. While no draw uses stencil it stays false, and those draws make no stencil calls at all.
    bool stencil_dirty_ = false;
    int target_w_ = kDisplayWidth, target_h_ = kDisplayHeight;
    Viewport viewport_{0, 0, kDisplayWidth, kDisplayHeight};
    Viewport scissor_{0, 0, kDisplayWidth, kDisplayHeight};
    bool scissor_on_ = false;
    bool viewport_clip_dirty_ = false;

    // Fences: scene numbers. The notification word holds the last finished scene's. Scene 1 is
    // the sentinel "nothing submitted yet", complete from the start; real scenes start at 2, so
    // nothing a real scene uses can look finished before its notification arrives.
    static constexpr uint64_t kNeverFence = ~uint64_t(0);  // after the device is lost
    volatile uint32_t* fence_word_ = nullptr;
    uint64_t scene_number_ = 2;  // of the scene in progress, or the next one
    uint64_t ended_scenes_ = 1;  // the last scene ended (submitted); 1: none
    uint64_t done_scene_ = 1;    // the last scene known finished

    // Bindings: split hot per-draw metadata (48 B/slot, 1.5 KiB total -> stays resident in
    // Cortex-A9's 32 KiB L1D cache) from cold owned-copy buffers (32 KiB, touched only on
    // non-borrowed set_constants / materialize_borrowed).
    struct ConstSlotStorage {
        alignas(16) uint8_t inline_buf[1024];
        std::vector<uint8_t> overflow;
    };
    struct ConstSlot {
        static constexpr size_t kInline = 1024;
        static constexpr uint64_t kGenKeyBit = uint64_t(1) << 63;
        const uint8_t* ptr = nullptr;
        size_t sz = 0;
        uint64_t gen = 1;
        uint64_t content_ver = 0;
        // Stable content identity for ProgramUbCache: renderer-supplied version (bit 63 = 0)
        // stays identical across A -> B -> A material switches, whereas unversioned uploads use
        // gen | kGenKeyBit (bit 63 = 1). Kept unchanged on byte-identical overwrites.
        uint64_t cache_key = kGenKeyBit | 1u;
        bool is_borrowed = false;
        void assign(ConstSlotStorage& st, const void* src, size_t n, uint64_t version = 0, bool is_fragment = false) {
            if (!is_borrowed && version != 0 && content_ver == version && sz == n) return;
            // For fragment CBs (which rarely contain per-draw world transforms), small CBs, and
            // unversioned uploads, check byte equality to preserve ProgramUbCache skips across
            // material switches. Large versioned vertex CBs (per-draw world matrices) almost always
            // differ, so skip the guaranteed-failing memcmp before copying.
            const size_t cmp_limit = is_fragment ? 512u : 96u;
            if (!is_borrowed && (version == 0 || n <= cmp_limit) && sz == n &&
                (n == 0 || (ptr && std::memcmp(ptr, src, n) == 0))) {
                content_ver = version;
                return;
            }
            is_borrowed = false;
            sz = n;
            if (n <= kInline) {
                if (n) std::memcpy(st.inline_buf, src, n);
                ptr = st.inline_buf;
            } else {
                st.overflow.resize(n);
                std::memcpy(st.overflow.data(), src, n);
                ptr = st.overflow.data();
            }
            content_ver = version;
            ++gen;
            cache_key = version != 0 ? version : (gen | kGenKeyBit);
        }
        void assign_borrowed(const void* src, size_t n, uint64_t version) {
            ptr = static_cast<const uint8_t*>(src);
            sz = n;
            is_borrowed = true;
            content_ver = version;
            if (version != 0) {
                cache_key = version;
            } else {
                ++gen;
                cache_key = gen | kGenKeyBit;
            }
        }
        void materialize_borrowed(ConstSlotStorage& st) {
            if (!is_borrowed) return;
            const uint8_t* src = ptr;
            const size_t n = sz;
            is_borrowed = false;
            if (n <= kInline) {
                if (n) std::memcpy(st.inline_buf, src, n);
                ptr = st.inline_buf;
            } else {
                st.overflow.resize(n);
                std::memcpy(st.overflow.data(), src, n);
                ptr = st.overflow.data();
            }
        }
        void clear_borrowed() {
            ptr = nullptr;
            sz = 0;
            is_borrowed = false;
            content_ver = 0;
            ++gen;
            cache_key = gen | kGenKeyBit;
        }
        const uint8_t* data() const { return ptr; }
        size_t size() const { return sz; }
    };
    ConstSlot constants_[2][kSlots];
    uint32_t borrowed_mask_[2] = {0, 0};
    void clear_borrowed_constants() {
        for (int s = 0; s < 2; ++s) {
            uint32_t m = borrowed_mask_[s];
            if (!m) continue;
            borrowed_mask_[s] = 0;
            while (m) {
                const int slot = __builtin_ctz(m);
                m &= m - 1u;
                constants_[s][slot].clear_borrowed();
            }
        }
    }
    void materialize_borrowed_constants() {
        for (int s = 0; s < 2; ++s) {
            uint32_t m = borrowed_mask_[s];
            if (!m) continue;
            borrowed_mask_[s] = 0;
            while (m) {
                const int slot = __builtin_ctz(m);
                m &= m - 1u;
                constants_[s][slot].materialize_borrowed(const_storage_[s][slot]);
            }
        }
    }
    GxmTexture* textures_[2][kSlots] = {};
    Sampler samplers_[2][kSlots];
    uint32_t sampler_keys_[2][kSlots] = {};

    // Programs.
    using VertexProgramKey = gxm::VertexProgramKey<SceGxmVertexAttribute, SceGxmVertexStream>;
    using VertexProgramKeyHash = gxm::VertexProgramKeyHash;
    struct FragmentProgramKey {
        uint64_t ps_serial = 0;
        uint64_t vs_serial = 0;
        uint8_t color_mask = 0;
        uint8_t color_func = 0;
        uint8_t alpha_func = 0;
        uint8_t color_src = 0;
        uint8_t color_dst = 0;
        uint8_t alpha_src = 0;
        uint8_t alpha_dst = 0;
        uint8_t pad = 0;
        bool operator==(const FragmentProgramKey& o) const {
            return ps_serial == o.ps_serial && vs_serial == o.vs_serial && color_mask == o.color_mask &&
                   color_func == o.color_func && alpha_func == o.alpha_func && color_src == o.color_src &&
                   color_dst == o.color_dst && alpha_src == o.alpha_src && alpha_dst == o.alpha_dst;
        }
    };
    struct FragmentProgramKeyHash {
        size_t operator()(const FragmentProgramKey& k) const noexcept {
            uint64_t pack = uint64_t(k.color_mask) | (uint64_t(k.color_func) << 8) | (uint64_t(k.alpha_func) << 16) |
                            (uint64_t(k.color_src) << 24) | (uint64_t(k.color_dst) << 32) |
                            (uint64_t(k.alpha_src) << 40) | (uint64_t(k.alpha_dst) << 48);
            uint64_t h = k.ps_serial * 0x9e3779b97f4a7c15ull ^ (k.vs_serial * 0xbf58476d1ce4e5b9ull) ^ pack;
            h ^= h >> 30;
            h *= 0xbf58476d1ce4e5b9ull;
            h ^= h >> 27;
            return size_t(h ^ (h >> 31));
        }
    };
    uint64_t fp_cache_epoch_ = 1;
    struct SceneStateCache {
        SceGxmVertexProgram* vp = nullptr;
        SceGxmFragmentProgram* fp = nullptr;
        gxm::BoundUbState ub[2]{};
        const void* secondary[2][gxm::kSecondarySlots]{};
        SceGxmCullMode cull = SCE_GXM_CULL_NONE;
        SceGxmDepthFunc zfunc = SCE_GXM_DEPTH_FUNC_ALWAYS;
        bool zwrite = false;
        int bias_factor = 0;
        int bias_units = 0;
        SceGxmPolygonMode poly_mode = SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
        SceGxmPrimitiveType prim = SCE_GXM_PRIMITIVE_TRIANGLES;
        bool cull_set = false, zfunc_set = false, zwrite_set = false, bias_set = false, poly_set = false;
        gxm::DrawStageCache draw{};
        bool stencil_active_set = false;
        bool stencil_two_sided = false;
        bool stencil_front_ccw = false;
        StencilState stencil_state{};
        SceGxmDepthFunc back_zfunc = SCE_GXM_DEPTH_FUNC_ALWAYS;
        bool back_zwrite = false;
        int back_bias_factor = 0;
        int back_bias_units = 0;
        SceGxmPolygonMode back_poly_mode = SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
        bool vp_rect_set = false;
        Viewport vp_rect{};
        bool clip_set = false;
        bool clip_all = false;
        unsigned clip_x0 = 0, clip_y0 = 0, clip_x1 = 0, clip_y1 = 0;
        const void* vstreams[17] = {};
        GxmTexture* tex[2][kSlots] = {};
        uint32_t smp_key[2][kSlots] = {};
    } state_cache_;
    // Per-scene GXM state cache maintained by draw() and cleared on init, begin_scene(), and clear().
    // Any new direct sceGxmSet* call outside draw() and clear() must call reset_scene_state_cache()
    // so cached state cannot drift from hardware state.
    void reset_scene_state_cache() {
        state_cache_.vp = nullptr;
        state_cache_.fp = nullptr;
        state_cache_.ub[0].clear();
        state_cache_.ub[1].clear();
        std::memset(state_cache_.secondary, 0, sizeof state_cache_.secondary);
        state_cache_.cull_set = state_cache_.zfunc_set = state_cache_.zwrite_set = false;
        state_cache_.bias_set = state_cache_.poly_set = false;
        state_cache_.draw.reset_scene();
        state_cache_.stencil_active_set = false;
        state_cache_.vp_rect_set = false;
        state_cache_.clip_set = false;
        viewport_clip_dirty_ = true;
        std::memset(state_cache_.vstreams, 0, sizeof state_cache_.vstreams);
        std::memset(state_cache_.tex, 0, sizeof state_cache_.tex);
    }
    std::unordered_map<VertexProgramKey, SceGxmVertexProgram*, VertexProgramKeyHash> vertex_programs_;
    std::unordered_map<FragmentProgramKey, SceGxmFragmentProgram*, FragmentProgramKeyHash> fragment_programs_;
    std::unique_ptr<GxmProgram> clear_vs_, clear_fs_;
    const SceGxmProgramParameter* clear_depth_param_ = nullptr;
    const SceGxmProgramParameter* clear_color_param_ = nullptr;
    SceGxmVertexProgram* clear_vp_ = nullptr;
    SceGxmFragmentProgram* clear_fp_color_ = nullptr;
    SceGxmFragmentProgram* clear_fp_depth_ = nullptr;
    float* clear_vertices_ = nullptr;
    uint16_t* linear_indices_ = nullptr;  // 0..65535 for non-indexed draws
    float* default_attribs_ = nullptr;    // kDefaultVertexAttribs: missing vertex channels
    std::unique_ptr<GxmTexture> fallback_texture_;
    TransientObjectPool<GridTexture> grid_tex_pool_;
    struct CachedGridTex {
        uint64_t version = 0;
        uint64_t scene = 0;
        uint64_t wrap_epoch = 0;
        int w = 0, h = 0;
        size_t stride = 0, size = 0;
        uint8_t* ptr = nullptr;
        SceGxmTexture tex{};
    };
    CachedGridTex grid_tex_cache_[8]{};
    uint8_t grid_tex_cache_next_ = 0;

    // Transient memory for update_buffer and generated indices, fenced per frame.
    Allocation transient_mem_;
    size_t transient_head_ = 0;
    std::deque<std::pair<std::pair<size_t, size_t>, uint64_t>> transient_frames_;  // ([start, end), fence)
    size_t transient_frame_start_ = 0;
    uint64_t transient_wrap_epoch_ = 1;
    size_t renamed_frame_bytes_ = 0;  // texture memory update_texture renamed this frame (reset at present)

    // Memory waiting for its fence, ordered by scene so an active scene never blocks older entries.
    gxm::RetiredQueue<Allocation> retired_;
    size_t texture_bytes_ = 0;        // live + retired texture/RT allocations, tracked directly
    size_t lpddr_tex_bytes_ = 0;      // live + retired non-depth textures/RTs spilled into LPDDR
    size_t lpddr_tex_peak_ = 0;
    size_t lpddr_depth_bytes_ = 0;    // live + retired depth/stencil targets in LPDDR
    size_t buffer_bytes_ = 0;         // live + retired vertex/index buffer allocations, tracked directly
    size_t lpddr_spill_logs_ = 0;
    size_t proactive_reclaim_logs_ = 0;
    uint64_t frame_index_ = 0;
    gxm::HeadroomReclaimConfig cdram_reclaim_cfg_{};
    gxm::HeadroomReclaimState cdram_reclaim_state_{};

    size_t draws_ = 0, scenes_ = 0;

    // Opt-in GXM CPU stage & per-draw profiling (RADICAL_GPU_PROFILE=1) and
    // per-scene hardware GPU timing (RADICAL_GPU_PROFILE=gpu or gpu-split).
    bool gpu_profile_enabled_ = false;
    bool gpu_profile_sync_ = false;
    bool gpu_profile_split_ = false;
    int gpu_win_lo_ = 0;
    int gpu_win_hi_ = 0x7fffffff;
    int gpu_dump_frame_ = -1;
    bool gpu_frame_active_ = false;
    int gpu_frame_num_ = -1;
    double gpu_frame_start_ = 0.0;
    float gpu_frame_gpu_sum_ms_ = 0.0f;
    Counters gpu_start_counters_{};
    float gpu_stage_ms_[int(GpuStage::Count)] = {};
    GpuStage gpu_open_stage_ = GpuStage::Frame;
    int gpu_stage_depth_ = 0;
    double gpu_stage_start_ = 0.0;
    std::string gpu_pass_label_;
    std::vector<GpuFrameTiming> gpu_completed_;
    double gxm_t_scene_ = 0.0, gxm_t_patch_ = 0.0, gxm_t_state_ = 0.0;
    double gxm_t_uniforms_ = 0.0, gxm_t_textures_ = 0.0, gxm_t_draw_ = 0.0;
    uint64_t gxm_profile_draws_ = 0, gxm_profile_scenes_ = 0;
    uint64_t gxm_ub_skip_ = 0, gxm_ub_pack_ = 0;
    // RADICAL_GPU_PROFILE=1: what draws change, how long each takes, and the scenes' begin and end in the window.
    uint64_t gxm_draw_hist_[6] = {};  // a draw's GXM time: < 5, < 10, < 20, < 50, < 100, >= 100 us
    uint64_t gxm_ub_bytes_[2] = {}, gxm_vp_sets_ = 0, gxm_fp_sets_ = 0, gxm_tex_sets_ = 0, gxm_stream_sets_ = 0;
    double gxm_t_begin_win_ = 0.0, gxm_t_end_win_ = 0.0;
    uint64_t gxm_scenes_win_ = 0;
    uint64_t gxm_end_hist_[5] = {};  // sceGxmEndScene: < 50, < 100, < 200, < 500, >= 500 us
    bool gxm_profile_window() const {
        return gpu_profile_enabled_ && gpu_frame_num_ >= gpu_win_lo_ && gpu_frame_num_ <= gpu_win_hi_;
    }
    uint64_t gxm_params_f32_ = 0, gxm_params_f16_ = 0, gxm_params_fallback_ = 0;
    bool gxm_profile_logged_ = false;

    bool gpu_sync_window_active() const {
        return gpu_profile_sync_ && gpu_frame_active_ && gpu_frame_num_ >= gpu_win_lo_ && gpu_frame_num_ <= gpu_win_hi_;
    }
    struct SceneBucket {
        uint64_t count = 0;
        double gpu_ms_sum = 0.0;
        double gpu_ms_max = 0.0;
        double sub_ms_sum = 0.0;
        double tot_ms_sum = 0.0;
        uint64_t draws_sum = 0;
        uint64_t tris_sum = 0;
        uint64_t clears_sum = 0;
        uint64_t stencil_draws_sum = 0;
    };
    bool scene_prof_active_ = false;
    double scene_prof_t0_ = 0.0;
    GpuStage scene_prof_stage_ = GpuStage::Frame;
    std::string scene_prof_target_;
    std::vector<std::string> scene_prof_passes_;
    bool scene_prof_loads_ds_ = false;
    bool scene_prof_stores_ds_ = false;
    uint32_t scene_prof_draws_ = 0;
    uint32_t scene_prof_tris_ = 0;
    uint32_t scene_prof_clears_ = 0;
    uint32_t scene_prof_stencil_draws_ = 0;
    std::vector<std::string> scene_prof_dump_;
    std::map<std::string, SceneBucket> gxm_scene_buckets_;
    uint64_t gxm_sync_frames_ = 0;
    double gxm_sync_gpu_sum_ms_ = 0.0;
    double gxm_sync_tot_sum_ms_ = 0.0;
    // Cold owned-copy backing storage placed at the end of GxmDevice so hot per-draw arrays
    // (constants_, borrowed_mask_, textures_, samplers_, sampler_keys_, state_cache_) stay
    // contiguous within Cortex-A9 L1D and ARMv7 immediate-offset reach.
    ConstSlotStorage const_storage_[2][kSlots];
};

GxmDevice* g_device = nullptr;
bool g_tried = false;

// Synchronization and lifetime state for non-blocking OOM reclaim of empty shared GXM LPDDR blocks.
// All GxmDevice accesses to heaps_[1] acquire g_lpddr_mu (a 4-byte WordLock on Vita, zero kernel
// objects). try_reclaim_empty_lpddr_for_oom() uses try_lock() only on the GXM owner thread when
// the device is not lost, so reentrancy from inside heaps_[1] or cross-thread calls never block or
// race with sceGxm* calls. Background threads flag g_lpddr_reclaim_requested for the next present().
platform::Mutex g_lpddr_mu;
Heap* g_lpddr_heap = nullptr;
std::atomic<SceUID> g_gxm_owner_tid{-1};
std::atomic<bool> g_gxm_lost{false};
std::atomic<bool> g_lpddr_reclaim_requested{false};

size_t GxmDevice::prewarm_lpddr(size_t target_bytes) {
    if (!heaps_[1]) return 0;
    std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
    return heaps_[1]->prewarm(target_bytes);
}

void* GxmDevice::fixed_alloc(SceKernelMemBlockType type, size_t size) {
    size = align_up(size, type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW ? 256 * 1024 : 4096);
    SceUID uid = sceKernelAllocMemBlock("radical_gxm_fixed", type, SceSize(size), nullptr);
    if (uid < 0) {
        RERROR("gxm", "sceKernelAllocMemBlock(%zu) failed: 0x%08x", size, unsigned(uid));
        return nullptr;
    }
    void* p = nullptr;
    sceKernelGetMemBlockBase(uid, &p);
    if (sceGxmMapMemory(p, SceSize(size), SceGxmMemoryAttribFlags(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0) {
        RERROR("gxm", "sceGxmMapMemory of a fixed block failed");
        sceKernelFreeMemBlock(uid);
        return nullptr;
    }
    fixed_blocks_.push_back({uid, p, 0});
    fixed_bytes_ += size;
    return p;
}

void* GxmDevice::usse_alloc(bool vertex, size_t size, unsigned& offset) {
    size = align_up(size, 4096);
    SceUID uid = sceKernelAllocMemBlock("radical_gxm_usse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SceSize(size), nullptr);
    if (uid < 0) {
        RERROR("gxm", "sceKernelAllocMemBlock(%zu) for USSE memory failed: 0x%08x", size, unsigned(uid));
        return nullptr;
    }
    void* p = nullptr;
    sceKernelGetMemBlockBase(uid, &p);
    int r = vertex ? sceGxmMapVertexUsseMemory(p, SceSize(size), &offset) : sceGxmMapFragmentUsseMemory(p, SceSize(size), &offset);
    if (r < 0) {
        RERROR("gxm", "mapping %s USSE memory failed: 0x%08x", vertex ? "vertex" : "fragment", unsigned(r));
        sceKernelFreeMemBlock(uid);
        return nullptr;
    }
    fixed_blocks_.push_back({uid, p, vertex ? 1 : 2});
    fixed_bytes_ += size;
    return p;
}

bool GxmDevice::init(void (*clear_failed)(Device*)) {
    track_alpha_ = env_switch("RADICAL_SPRITE_SPOT_OPAQUE", false);
    if (const char* step = std::getenv("RADICAL_SPRITE_LIGHT_GRID"); track_alpha_ && step) {
        if (!std::strcmp(step, "16")) grid_spacing_ = 16;
        if (!std::strcmp(step, "24")) grid_spacing_ = 24;
    }
    if (track_alpha_) RLOG("gxm", "tracking target alpha for sprite spotlights");
    SceGxmInitializeParams ip;
    std::memset(&ip, 0, sizeof ip);
    ip.flags = 0;
    ip.displayQueueMaxPendingCount = kMaxPendingSwaps;
    ip.displayQueueCallback = display_callback;
    ip.displayQueueCallbackDataSize = sizeof(DisplayData);
    ip.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    int r = sceGxmInitialize(&ip);
    if (r < 0) {
        RERROR("gxm", "sceGxmInitialize failed: 0x%08x", unsigned(r));
        return false;
    }
    gxm_up_ = true;
    // CDRAM blocks are 256 KiB-granular; heap blocks of 16 MiB, LPDDR ones of 4 MiB.
    heaps_[0] = new Heap(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, kCdramBlock, 256 * 1024, "CDRAM");
    heaps_[1] = new Heap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size_t(4) << 20, 4096, "LPDDR");
    {
        std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
        g_lpddr_heap = heaps_[1];
    }
    g_gxm_lost.store(false, std::memory_order_release);
    g_lpddr_reclaim_requested.store(false, std::memory_order_release);
    g_gxm_owner_tid.store(sceKernelGetThreadId(), std::memory_order_release);
    cdram_reclaim_cfg_.target_kernel_free = kDefaultCdramHeadroom;
    cdram_reclaim_cfg_.emergency_kernel_free = kDefaultCdramEmergencyHeadroom;
    cdram_reclaim_cfg_.min_reclaim_bytes = kProactiveReclaimMinBytes;
    cdram_reclaim_cfg_.max_attempts = kProactiveReclaimMaxAttempts;
    cdram_reclaim_cfg_.empty_cooldown_frames = kProactiveReclaimCooldownFrames;
    cdram_reclaim_cfg_.empty_shared_idle_frames = kTrimEmptyBlockIdleFrames;
    if (const char* e = std::getenv("RADICAL_CDRAM_HEADROOM_MIB"); e && *e) {
        char* end = nullptr;
        const long v = std::strtol(e, &end, 10);
        if (end != e && *end == '\0' && v >= 0 && v <= 96) {
            cdram_reclaim_cfg_.target_kernel_free = size_t(v) << 20;
            if (cdram_reclaim_cfg_.emergency_kernel_free > cdram_reclaim_cfg_.target_kernel_free)
                cdram_reclaim_cfg_.emergency_kernel_free = cdram_reclaim_cfg_.target_kernel_free;
            RLOG("gxm", "CDRAM headroom reclaim target overridden to %ld MiB (RADICAL_CDRAM_HEADROOM_MIB)", v);
        }
    }
    if (const char* e = std::getenv("RADICAL_CDRAM_EMERGENCY_MIB"); e && *e) {
        char* end = nullptr;
        const long v = std::strtol(e, &end, 10);
        if (end != e && *end == '\0' && v >= 0 && v <= 96) {
            cdram_reclaim_cfg_.emergency_kernel_free = size_t(v) << 20;
            RLOG("gxm", "CDRAM emergency reclaim floor overridden to %ld MiB (RADICAL_CDRAM_EMERGENCY_MIB)", v);
        }
    }

    void* vdm = fixed_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE);
    void* vring = fixed_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE);
    void* fring = fixed_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE);
    unsigned fusse_off = 0;
    void* fusse = usse_alloc(false, SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE, fusse_off);
    if (!vdm || !vring || !fring || !fusse) return false;
    SceGxmContextParams cp;
    std::memset(&cp, 0, sizeof cp);
    context_host_mem_ = std::malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    if (!context_host_mem_) return false;
    cp.hostMem = context_host_mem_;
    cp.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    cp.vdmRingBufferMem = vdm;
    cp.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    cp.vertexRingBufferMem = vring;
    cp.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    cp.fragmentRingBufferMem = fring;
    cp.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferMem = fusse;
    cp.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferOffset = fusse_off;
    r = sceGxmCreateContext(&cp, &ctx_);
    if (r < 0) {
        RERROR("gxm", "sceGxmCreateContext failed: 0x%08x", unsigned(r));
        ctx_ = nullptr;
        return false;
    }

    // The display ring, cleared to opaque black, and the back buffer's depth.
    for (int i = 0; i < kDisplayBuffers; i++) {
        display_data_[i] = fixed_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, size_t(4) * kDisplayStride * kDisplayHeight);
        if (!display_data_[i]) return false;
        auto* px = static_cast<uint32_t*>(display_data_[i]);
        for (int k = 0; k < kDisplayStride * kDisplayHeight; k++) px[k] = 0xff000000u;
        sceGxmColorSurfaceInit(&display_surface_[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                               SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, kDisplayWidth,
                               kDisplayHeight, kDisplayStride, display_data_[i]);
        r = sceGxmSyncObjectCreate(&display_sync_[i]);
        if (r < 0) {
            RERROR("gxm", "sceGxmSyncObjectCreate failed: 0x%08x", unsigned(r));
            display_sync_[i] = nullptr;
            return false;
        }
    }
    {
        unsigned w = align_up(kDisplayWidth, SCE_GXM_TILE_SIZEX), h = align_up(kDisplayHeight, SCE_GXM_TILE_SIZEY);
        void* d = fixed_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size_t(4) * w * h);
        if (!d) return false;
        display_depth_data_ = d;
        display_depth_tex_.desc = {kDisplayWidth, kDisplayHeight, 1, Format::D24S8, true};
        display_depth_tex_.is_depth_target = true;
        display_depth_tex_.has_stencil = true;
        sceGxmDepthStencilSurfaceInit(&display_depth_tex_.depth, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
                                      SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, w, d, nullptr);
        sceGxmDepthStencilSurfaceSetBackgroundDepth(&display_depth_tex_.depth, 0.0f);  // reversed Z: far is 0
        const int dtr = sceGxmTextureInitTiled(&display_depth_tex_.tex, d, SCE_GXM_TEXTURE_FORMAT_X8U24_SD,
                                               unsigned(kDisplayWidth), unsigned(kDisplayHeight), 0);
        if (dtr >= 0) {
            display_depth_tex_.tiled = true;
            display_depth_tex_.tile_stride_px = w;
            display_depth_tex_.sampleable_depth = true;
        } else {
            RERROR("gxm", "sceGxmTextureInitTiled(display depth %dx%d) failed: 0x%08x", kDisplayWidth, kDisplayHeight,
                   unsigned(dtr));
        }
    }

    // The shader patcher.
    const unsigned patcher_bytes = 256 * 1024, usse_bytes = 256 * 1024;
    void* pbuf = fixed_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, patcher_bytes);
    unsigned vusse_off = 0, fusse_off2 = 0;
    void* vusse = usse_alloc(true, usse_bytes, vusse_off);
    void* fusse2 = usse_alloc(false, usse_bytes, fusse_off2);
    if (!pbuf || !vusse || !fusse2) return false;
    SceGxmShaderPatcherParams pp;
    std::memset(&pp, 0, sizeof pp);
    pp.hostAllocCallback = patcher_alloc;
    pp.hostFreeCallback = patcher_free;
    pp.bufferMem = pbuf;
    pp.bufferMemSize = patcher_bytes;
    pp.vertexUsseMem = vusse;
    pp.vertexUsseMemSize = usse_bytes;
    pp.vertexUsseOffset = vusse_off;
    pp.fragmentUsseMem = fusse2;
    pp.fragmentUsseMemSize = usse_bytes;
    pp.fragmentUsseOffset = fusse_off2;
    r = sceGxmShaderPatcherCreate(&pp, &patcher_);
    if (r < 0) {
        RERROR("gxm", "sceGxmShaderPatcherCreate failed: 0x%08x", unsigned(r));
        patcher_ = nullptr;
        return false;
    }

    // Fixed geometry: the clear triangle, sequential indices, default attribute values.
    linear_indices_ = static_cast<uint16_t*>(fixed_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 65536 * 2 + 4096));
    if (!linear_indices_) return false;
    for (uint32_t i = 0; i < 65536; i++) linear_indices_[i] = uint16_t(i);
    clear_vertices_ = reinterpret_cast<float*>(linear_indices_ + 65536);
    // Exact viewport quad in NDC [-1, 1]^2 (two triangles): sceGxmSetRegionClip clips at 32x32 tile
    // granularity, so an oversized fullscreen triangle would spill outside a letterboxed/pillarboxed viewport.
    const float quad[12] = {-1, -1, 1, -1, 1, 1, -1, -1, 1, 1, -1, 1};
    std::memcpy(clear_vertices_, quad, sizeof quad);
    default_attribs_ = clear_vertices_ + 12;
    std::memcpy(default_attribs_, kDefaultVertexAttribs, sizeof kDefaultVertexAttribs);
    const float identity_weights[4] = {1, 0, 0, 0};
    std::memcpy(default_attribs_ + 16, identity_weights, sizeof identity_weights);

    fence_word_ = sceGxmGetNotificationRegion();
    *fence_word_ = 1;  // the sentinel scene 1: complete

    transient_mem_ = alloc(1, size_t(1) << 20, 16, false, AllocKind::Transient);
    if (!transient_mem_) return false;

    // A white texel for unbound texture slots.
    TextureDesc td;
    td.width = td.height = 1;
    const uint8_t white[4] = {255, 255, 255, 255};
    auto t = create_texture(td, white, 0);
    if (!t) return false;
    fallback_texture_.reset(static_cast<GxmTexture*>(t.release()));

    for (int st = 0; st < 2; st++) {
        for (int u = 0; u < kSlots; u++) {
            samplers_[st][u] = Sampler();
            sampler_keys_[st][u] = pack_sampler_key(samplers_[st][u]);
        }
    }

    // Configure SceCommonDialog once GXM is ready (required before SceNpTrophySetupDialogInit).
    {
        static bool common_dialog_configured = false;
        if (!common_dialog_configured) {
            SceAppUtilInitParam app_init{};
            SceAppUtilBootParam app_boot{};
            sceAppUtilInit(&app_init, &app_boot);  // harmless if already initialized
            SceCommonDialogConfigParam cfg;
            sceCommonDialogConfigParamInit(&cfg);
            int lang = 0, enter_btn = 0;
            if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &lang) >= 0)
                cfg.language = static_cast<SceSystemParamLang>(lang);
            if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_ENTER_BUTTON, &enter_btn) >= 0)
                cfg.enterButtonAssign = static_cast<SceSystemParamEnterButtonAssign>(enter_btn);
            const int cr = sceCommonDialogSetConfigParam(&cfg);
            if (cr < 0) RWARN("gxm", "sceCommonDialogSetConfigParam failed: 0x%08x", unsigned(cr));
            common_dialog_configured = true;
        }
    }
    if (!make_internal_programs()) {
        if (clear_failed) clear_failed(this);
        return false;
    }
    if (const char* rs = std::getenv("RADICAL_GXM_READBACK_SYNC"); rs && *rs) {
        vita3k_readback_sync_ = env_switch_value(rs, true);
        RLOG("gxm", "surface readback sync: %s (RADICAL_GXM_READBACK_SYNC=%s)",
             vita3k_readback_sync_ ? "on (Vita3K workaround)" : "off (direct CDRAM)", rs);
    } else {
        vita3k_readback_sync_ = probe_vita3k_readback_sync();
        RLOG("gxm", "surface readback sync: %s (auto-probed)",
             vita3k_readback_sync_ ? "on (Vita3K workaround)" : "off (direct CDRAM)");
    }
    if (const char* gp = std::getenv("RADICAL_GPU_PROFILE"); gp && *gp) {
        if (std::strcmp(gp, "1") == 0) {
            gpu_profile_enabled_ = true;
            if (const char* win = std::getenv("RADICAL_GPU_PROFILE_WINDOW"); win && *win) {
                int lo = 0, hi = 0x7fffffff;
                if (std::sscanf(win, "%d-%d", &lo, &hi) == 2 && hi >= lo) {
                    gpu_win_lo_ = lo;
                    gpu_win_hi_ = hi;
                }
            }
            RLOG("gxm", "GXM CPU-submit profiling on (RADICAL_GPU_PROFILE=1, frames %d-%d; timings are submitting-thread "
                 "CPU time, not GPU time)", gpu_win_lo_, gpu_win_hi_);
        } else if (std::strcmp(gp, "gpu") == 0 || std::strcmp(gp, "gpu-split") == 0) {
            gpu_profile_enabled_ = true;
            gpu_profile_sync_ = true;
            gpu_profile_split_ = (std::strcmp(gp, "gpu-split") == 0);
            if (const char* win = std::getenv("RADICAL_GPU_PROFILE_WINDOW"); win && *win) {
                int lo = 0, hi = 0x7fffffff;
                if (std::sscanf(win, "%d-%d", &lo, &hi) == 2 && hi >= lo) {
                    gpu_win_lo_ = lo;
                    gpu_win_hi_ = hi;
                }
            }
            if (const char* df = std::getenv("RADICAL_GPU_DUMP_FRAME"); df && *df) {
                gpu_dump_frame_ = std::atoi(df);
            }
            RLOG("gxm", "GXM hardware GPU scene profiling on (RADICAL_GPU_PROFILE=%s, window=%d-%d, dump_frame=%d)",
                 gp, gpu_win_lo_, gpu_win_hi_, gpu_dump_frame_);
        }
    }
    if (const char* sk = std::getenv("RADICAL_GXM_SKIP_DRAWS"); sk && *sk) {
        std::string all(sk);
        size_t at = 0;
        while (at <= all.size()) {
            size_t comma = all.find(',', at);
            if (comma == std::string::npos) comma = all.size();
            if (comma > at) skip_draws_.push_back(all.substr(at, comma - at));
            at = comma + 1;
        }
        RWARN("gxm", "RADICAL_GXM_SKIP_DRAWS=%s: draws of those programs aren't submitted (a diagnostic)", sk);
    }
    if (const char* lc = std::getenv("RADICAL_GXM_LAZY_CLEARS"); lc && std::strcmp(lc, "1") == 0) {
        lazy_clears_ = true;
        RLOG("gxm", "lazy clears on (RADICAL_GXM_LAZY_CLEARS=1): clears nothing observes draw no triangle");
    }
    if (const char* cb = std::getenv("RADICAL_GXM_COPY_BENCH"); cb && std::strcmp(cb, "1") == 0) copy_bench();
    gxm::MemoryStats ms = stats();
    RLOG("gxm", "GXM ready: display 3 x %dx%d in CDRAM, %.1f MiB fixed; shader compiler %s", kDisplayWidth,
         kDisplayHeight, double(ms.fixed) / 1048576.0, gxm::compiler_loaded() ? "loaded" : "deferred");
    return true;
}

void GxmDevice::shutdown() {
    // Disarm OOM LPDDR reclaim before any GXM/heap teardown begins.
    g_gxm_owner_tid.store(-1, std::memory_order_release);
    {
        std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
        g_lpddr_heap = nullptr;
    }
    // Reverse order of init. Also runs after a failed init, so every step checks what exists.
    if (!skip_draws_.empty()) RLOG("gxm", "RADICAL_GXM_SKIP_DRAWS: %llu draws not submitted", (unsigned long long)skipped_draws_);
    if (cdram_reclaim_state_.proactive_triggers > 0 || cdram_reclaim_state_.oom_reclaims > 0) {
        RLOG("gxm",
             "CDRAM reclaim summary: proactive triggers %llu (emergency %llu, satisfied %llu, reclaimed %.2f MiB, "
             "cooldown-skipped %llu), OOM reclaims %llu",
             (unsigned long long)cdram_reclaim_state_.proactive_triggers,
             (unsigned long long)cdram_reclaim_state_.proactive_emergency_triggers,
             (unsigned long long)cdram_reclaim_state_.proactive_satisfied,
             double(cdram_reclaim_state_.proactive_bytes_reclaimed) / 1048576.0,
             (unsigned long long)cdram_reclaim_state_.proactive_skipped_cooldown,
             (unsigned long long)cdram_reclaim_state_.oom_reclaims);
    }
    if (ctx_) {
        end_scene();
        sceGxmFinish(ctx_);
    }
    if (gxm_up_) sceGxmDisplayQueueFinish();
    // Patched programs first, then registrations, then the patcher.
    for (ProgramRelease& r : program_releases_) release_programs(r);
    program_releases_.clear();
    if (patcher_) {
        for (auto& [key, vp] : vertex_programs_)
            if (vp) sceGxmShaderPatcherReleaseVertexProgram(patcher_, vp);
        for (auto& [key, fp] : fragment_programs_)
            if (fp) sceGxmShaderPatcherReleaseFragmentProgram(patcher_, fp);
        if (clear_vp_) sceGxmShaderPatcherReleaseVertexProgram(patcher_, clear_vp_);
        if (clear_fp_color_) sceGxmShaderPatcherReleaseFragmentProgram(patcher_, clear_fp_color_);
        if (clear_fp_depth_) sceGxmShaderPatcherReleaseFragmentProgram(patcher_, clear_fp_depth_);
        for (GxmProgram* p : {clear_vs_.get(), clear_fs_.get()})
            if (p && p->id) {
                sceGxmShaderPatcherUnregisterProgram(patcher_, p->id);
                p->id = nullptr;
            }
    }
    vertex_programs_.clear();
    fragment_programs_.clear();
    ++fp_cache_epoch_;
    reset_scene_state_cache();
    clear_vp_ = nullptr;
    clear_fp_color_ = clear_fp_depth_ = nullptr;
    clear_vs_.reset();
    clear_fs_.reset();
    if (patcher_) {
        // Registrations of programs still alive elsewhere go with the patcher.
        sceGxmShaderPatcherDestroy(patcher_);
        patcher_ = nullptr;
    }
    for (auto& [key, rt] : targets_)
        if (rt) sceGxmDestroyRenderTarget(rt);
    targets_.clear();
    fallback_texture_.reset();  // its memory goes with the heaps
    grid_tex_pool_.reset();
    for (CachedGridTex& ce : grid_tex_cache_) ce = CachedGridTex{};
    transient_wrap_epoch_++;
    for (SceGxmSyncObject*& s : display_sync_)
        if (s) {
            sceGxmSyncObjectDestroy(s);
            s = nullptr;
        }
    if (ctx_) {
        sceGxmDestroyContext(ctx_);
        ctx_ = nullptr;
    }
    std::free(context_host_mem_);
    context_host_mem_ = nullptr;
    retired_.clear();
    transient_frames_.clear();
    transient_mem_ = Allocation();
    texture_bytes_ = 0;
    lpddr_tex_bytes_ = 0;
    lpddr_tex_peak_ = 0;
    lpddr_depth_bytes_ = 0;
    buffer_bytes_ = 0;
    for (Heap*& h : heaps_) {
        delete h;
        h = nullptr;
    }
    for (auto it = fixed_blocks_.rbegin(); it != fixed_blocks_.rend(); ++it) {
        if (it->usse == 1) sceGxmUnmapVertexUsseMemory(it->base);
        else if (it->usse == 2) sceGxmUnmapFragmentUsseMemory(it->base);
        else sceGxmUnmapMemory(it->base);
        sceKernelFreeMemBlock(it->uid);
    }
    fixed_blocks_.clear();
    fixed_bytes_ = 0;
    display_depth_data_ = nullptr;
    display_depth_tex_.is_depth_target = false;
    display_depth_tex_.sampleable_depth = false;
    if (gxm_up_) {
        sceGxmTerminate();
        gxm_up_ = false;
    }
}

void GxmDevice::lose(const char* why) {
    if (lost_) return;
    lost_ = true;
    g_gxm_lost.store(true, std::memory_order_release);
    RERROR("gxm", "GXM device lost: %s. Nothing more is drawn, and memory the GPU may still use is never reused", why);
}

std::unique_ptr<GxmProgram> GxmDevice::internal_program(Stage stage, const char* source) {
    for (int attempt = 0; attempt < 2; attempt++) {
        gxm::CompileResult c;
        if (!gxm::compile(stage, source, {}, c, attempt > 0)) {
            RERROR("gxm", "the %s clear program doesn't compile: %s", stage == Stage::Vertex ? "vertex" : "fragment",
                   c.log.c_str());
            return nullptr;
        }
        if (!c.from_cache) {
            const uint64_t key = gxm::cache_key(stage, source, {});
            RWARN("gxm", "shader cache miss (%016llx): internal %s clear program compiled at run time in %.1f ms",
                  (unsigned long long)key, stage == Stage::Vertex ? "vertex" : "fragment", c.seconds * 1000.0);
        }
        auto p = create_program(stage, c.gxp.data(), c.gxp.size(), nullptr);
        if (p) return std::unique_ptr<GxmProgram>(static_cast<GxmProgram*>(p.release()));
        if (!c.from_cache) return nullptr;
        RWARN("gxm", "the cached clear program was rejected: compiling it again");
    }
    return nullptr;
}

bool GxmDevice::make_internal_programs() {
    clear_vs_ = internal_program(Stage::Vertex, gxm::kClearVertexCg);
    clear_fs_ = internal_program(Stage::Fragment, gxm::kClearFragmentCg);
    if (!clear_vs_ || !clear_fs_) return false;
    clear_depth_param_ = sceGxmProgramFindParameterByName(clear_vs_->gxp, "depth");
    clear_color_param_ = sceGxmProgramFindParameterByName(clear_fs_->gxp, "color");
    const SceGxmProgramParameter* pos = sceGxmProgramFindParameterByName(clear_vs_->gxp, "position");
    if (!clear_depth_param_ || !clear_color_param_ || !pos) {
        RERROR("gxm", "the clear programs lack their parameters");
        return false;
    }
    SceGxmVertexAttribute a;
    a.streamIndex = 0;
    a.offset = 0;
    a.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    a.componentCount = 2;
    a.regIndex = uint16_t(sceGxmProgramParameterGetResourceIndex(pos));
    SceGxmVertexStream s;
    s.stride = 8;
    s.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    int r = sceGxmShaderPatcherCreateVertexProgram(patcher_, clear_vs_->id, &a, 1, &s, 1, &clear_vp_);
    if (r < 0) {
        RERROR("gxm", "patching the clear vertex program failed: 0x%08x", unsigned(r));
        clear_vp_ = nullptr;
        return false;
    }
    SceGxmBlendInfo color{}, none{};
    color.colorMask = SCE_GXM_COLOR_MASK_ALL;
    color.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
    color.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
    color.colorSrc = color.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    color.colorDst = color.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    none = color;
    none.colorMask = SCE_GXM_COLOR_MASK_NONE;
    r = sceGxmShaderPatcherCreateFragmentProgram(patcher_, clear_fs_->id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                 SCE_GXM_MULTISAMPLE_NONE, &color, clear_vs_->gxp, &clear_fp_color_);
    if (r < 0) {
        RERROR("gxm", "patching the colour clear program failed: 0x%08x", unsigned(r));
        clear_fp_color_ = nullptr;
        return false;
    }
    r = sceGxmShaderPatcherCreateFragmentProgram(patcher_, clear_fs_->id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                 SCE_GXM_MULTISAMPLE_NONE, &none, clear_vs_->gxp, &clear_fp_depth_);
    if (r < 0) {
        RERROR("gxm", "patching the depth-only clear program failed: 0x%08x", unsigned(r));
        clear_fp_depth_ = nullptr;
        return false;
    }
    return true;
}

// Detects whether rendered CDRAM surfaces become visible to CPU reads directly after finish()
// (real PS Vita hardware: SGX543 writes uncached CDRAM directly) or require Vita3K's touch +
// empty-scenes + delay workaround (host-side surface cache with async copyback).
bool GxmDevice::probe_vita3k_readback_sync() {
    profile::Excluded excl;
    const double saved_gpu_wait = g_gpu_wait;
    const double saved_frame_gpu_wait = g_frame_gpu_wait;
    const size_t saved_scenes = scenes_;
    const size_t saved_clear_only = clear_only_scenes_;
    const bool had_target = targets_.find({32, 32}) != targets_.end();

    TextureDesc td;
    td.width = 32;
    td.height = 32;
    td.format = Format::RGBA8;
    td.render_target = true;
    td.fast_memory_only = true;
    td.no_reclaim = true;
    auto base_rt = create_texture(td, nullptr, 0);
    auto* rt = static_cast<GxmTexture*>(base_rt.get());
    bool direct_visible = false;
    if (rt && rt->mem.ptr) {
        auto probe_clear = [&](const float rgba[4], uint32_t expected) -> bool {
            bind(rt, nullptr);
            viewport_ = {0, 0, 32, 32};
            begin_scene(/*readback_sync=*/true);
            if (!in_scene_) return false;
            const bool drew = scene_quad(clear_fp_color_, false, false, rgba);
            if (!finish() || !drew) return false;
            const uint32_t px = *reinterpret_cast<const volatile uint32_t*>(rt->mem.ptr);
            return px == expected;
        };
        // Two distinct non-zero clears: the first tests initial visibility without a prior page
        // touch; the second catches an emulator that faults in the first read once and leaves
        // subsequent renders stale without empty sync scenes.
        const float kMagenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};  // ABGR8: 0xFFFF00FF
        const float kGreen[4]   = {0.0f, 1.0f, 0.0f, 1.0f};  // ABGR8: 0xFF00FF00
        direct_visible = probe_clear(kMagenta, 0xFFFF00FFu) && probe_clear(kGreen, 0xFF00FF00u);
    }
    bind(nullptr, nullptr);
    viewport_ = {0, 0, kDisplayWidth, kDisplayHeight};
    // g_device is still null during init(), so ~GxmTexture() won't retire rt->mem on its own.
    if (rt) {
        forget(rt);
        if (rt->mem) {
            retire(rt->mem, rt->last_use);
            rt->mem = Allocation();
        }
    }
    base_rt.reset();
    if (!had_target && !lost_) {
        auto it = targets_.find({32, 32});
        if (it != targets_.end()) {
            if (it->second) sceGxmDestroyRenderTarget(it->second);
            targets_.erase(it);
        }
    }
    // Restore counters so init's 32x32 probe is invisible to frame and probe statistics.
    scenes_ = saved_scenes;
    clear_only_scenes_ = saved_clear_only;
    g_gpu_wait = saved_gpu_wait;
    g_frame_gpu_wait = saved_frame_gpu_wait;
    return !direct_visible;
}

// --- programs going away -----------------------------------------------------------------------

void GxmDevice::release_programs(ProgramRelease& r) {
    if (!patcher_) return;
    for (SceGxmVertexProgram* vp : r.vertex) sceGxmShaderPatcherReleaseVertexProgram(patcher_, vp);
    for (SceGxmFragmentProgram* fp : r.fragment) sceGxmShaderPatcherReleaseFragmentProgram(patcher_, fp);
    r.vertex.clear();
    r.fragment.clear();
    if (r.id) {
        int e = sceGxmShaderPatcherUnregisterProgram(patcher_, r.id);
        if (e < 0) RWARN("gxm", "sceGxmShaderPatcherUnregisterProgram failed: 0x%08x", unsigned(e));
        r.id = nullptr;
    }
}

void GxmDevice::release_program(GxmProgram* p) {
    if (!p->id || !patcher_) return;
    // Every patched variant made from it (as the vertex or the fragment program, or as the
    // vertex program a fragment variant was patched against) goes with it.
    ProgramRelease r;
    r.fence = current_fence();
    r.id = p->id;
    r.blob = std::move(p->blob);
    p->id = nullptr;
    p->gxp = nullptr;
    p->last_fp[0].valid = p->last_fp[1].valid = false;
    p->rigid_vs.reset();
    p->vp_cache.reset();
    p->fp_cache.reset();
    for (auto it = vertex_programs_.begin(); it != vertex_programs_.end();) {
        if (it->first.vs_serial == p->serial) {
            if (it->second) {
                if (state_cache_.vp == it->second) {
                    state_cache_.vp = nullptr;
                    state_cache_.ub[0].clear();
                }
                r.vertex.push_back(it->second);
            }
            it = vertex_programs_.erase(it);
        } else {
            ++it;
        }
    }
    bool erased_fp = false;
    for (auto it = fragment_programs_.begin(); it != fragment_programs_.end();) {
        if (it->first.ps_serial == p->serial || it->first.vs_serial == p->serial) {
            if (it->second) {
                if (state_cache_.fp == it->second) {
                    state_cache_.fp = nullptr;
                    state_cache_.draw.invalidate_fp();
                    state_cache_.ub[1].clear();
                }
                r.fragment.push_back(it->second);
            }
            it = fragment_programs_.erase(it);
            erased_fp = true;
        } else {
            ++it;
        }
    }
    if (erased_fp) ++fp_cache_epoch_;
    state_cache_.draw.on_program_released(p);
    // Released, and the registration with them, once no scene in flight can run the variants.
    program_releases_.push_back(std::move(r));
    collect_retired();
}

// --- memory ----------------------------------------------------------------------------------

size_t GxmDevice::query_kernel_cdram_free() const {
    SceKernelFreeMemorySizeInfo fm;
    std::memset(&fm, 0, sizeof fm);
    fm.size = sizeof fm;
    size_t kfree = SIZE_MAX;
    if (sceKernelGetFreeMemorySize(&fm) >= 0) kfree = gxm::clamp_kernel_free_bytes(uint32_t(fm.size_cdram));
    if (heaps_[0]) {
        const size_t cap_rem = heaps_[0]->cap_remaining();
        if (cap_rem != SIZE_MAX) kfree = std::min(kfree, cap_rem);
    }
    return kfree;
}

size_t GxmDevice::query_kernel_user_free() const {
    SceKernelFreeMemorySizeInfo fm;
    std::memset(&fm, 0, sizeof fm);
    fm.size = sizeof fm;
    if (sceKernelGetFreeMemorySize(&fm) >= 0) return gxm::clamp_kernel_free_bytes(uint32_t(fm.size_user));
    return SIZE_MAX;
}

Allocation GxmDevice::alloc(int heap, size_t size, size_t align, bool fallback, AllocKind kind, bool allow_reclaim) {
    collect_retired();
    Allocation a;
    size_t got = 0;
    auto record = [&](uint8_t* p, int h) {
        a.ptr = p;
        a.size = got;
        a.heap = h;
        a.kind = kind;
        if (kind == AllocKind::Texture) {
            texture_bytes_ += got;
            if (h == 1) {
                lpddr_tex_bytes_ += got;
                if (lpddr_tex_bytes_ > lpddr_tex_peak_) lpddr_tex_peak_ = lpddr_tex_bytes_;
            }
        } else if (kind == AllocKind::Depth) {
            texture_bytes_ += got;
            if (h == 1) lpddr_depth_bytes_ += got;
        } else if (kind == AllocKind::Buffer) {
            buffer_bytes_ += got;
        }
        return a;
    };
    if (heap == 0) {
        const uint64_t triggers_before = cdram_reclaim_state_.proactive_triggers;
        const uint64_t emergency_before = cdram_reclaim_state_.proactive_emergency_triggers;
        const uint64_t satisfied_before = cdram_reclaim_state_.proactive_satisfied;
        const uint64_t bytes_before = cdram_reclaim_state_.proactive_bytes_reclaimed;
        uint8_t* p = gxm::alloc_with_reclaim(
            heaps_[0]->raw(), size, align, got, allow_reclaim, frame_index_, cdram_reclaim_cfg_, cdram_reclaim_state_,
            [&] { return query_kernel_cdram_free(); },
            [&](size_t bytes, ReclaimMode mode) { return reclaim_memory(bytes, mode); },
            [&] { collect_retired(); });
        if (cdram_reclaim_state_.proactive_triggers != triggers_before) {
            static const bool mem_log = [] {
                const char* v = std::getenv("RADICAL_MEM_LOG");
                return v && *v && std::strcmp(v, "0") != 0;
            }();
            if (proactive_reclaim_logs_ < (mem_log ? size_t(256) : size_t(16))) {
                const size_t kfree = query_kernel_cdram_free();
                const gxm::HeapStats cs = heaps_[0]->stats();
                const char* tier =
                    cdram_reclaim_state_.proactive_emergency_triggers != emergency_before ? "emergency" : "soft";
                const char* outcome = cdram_reclaim_state_.proactive_satisfied != satisfied_before
                                          ? (p ? "kept headroom" : "oom")
                                          : (p ? "grew below headroom" : "oom");
                RLOG("gxm",
                     "proactive CDRAM reclaim #%zu (%s): req %.1f KiB -> %s (reclaimed %.2f MiB; CDRAM used %.1f/%.1f MiB, "
                     "kern_free %.1f MiB)",
                     ++proactive_reclaim_logs_, tier, double(size) / 1024.0, outcome,
                     double(cdram_reclaim_state_.proactive_bytes_reclaimed - bytes_before) / 1048576.0,
                     double(cs.used) / 1048576.0, double(cs.reserved) / 1048576.0,
                     kfree == SIZE_MAX ? -1.0 : double(kfree) / 1048576.0);
            }
        }
        if (p) return record(p, 0);
    } else {
        uint8_t* p = nullptr;
        {
            std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
            p = heaps_[heap]->alloc(size, align, got);
        }
        if (p) return record(p, heap);
    }
    if (fallback && heap == 0) {
        uint8_t* p = nullptr;
        {
            std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
            p = heaps_[1]->alloc(size, align, got);
        }
        if (p) {
            if (kind == AllocKind::Texture) {
                RWARN_ONCE("gxm", "CDRAM is full: textures go to LPDDR from now on (%zu KiB)", size >> 10);
                static const bool mem_log = [] {
                    const char* v = std::getenv("RADICAL_MEM_LOG");
                    return v && *v && std::strcmp(v, "0") != 0;
                }();
                if (lpddr_spill_logs_ < (mem_log ? size_t(256) : size_t(8))) {
                    const gxm::HeapStats cs = heaps_[0]->stats();
                    gxm::HeapStats ls;
                    {
                        std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
                        ls = heaps_[1]->stats();
                    }
                    const gxm::FreeMemory fm = gxm::free_memory();
                    RLOG("gxm",
                         "LPDDR spill #%zu: req %.1f KiB (got %.1f KiB); CDRAM used %.1f/%.1f MiB (%zu blks, heap_free %.1f, "
                         "kern_free %.1f, for_tex %.1f); LPDDR used %.1f/%.1f MiB (tex_spill %.1f MiB)",
                         ++lpddr_spill_logs_, double(size) / 1024.0, double(got) / 1024.0,
                         double(cs.used) / 1048576.0, double(cs.reserved) / 1048576.0, cs.blocks,
                         double(fm.heap_cdram) / 1048576.0, double(fm.kernel_cdram) / 1048576.0,
                         double(fm.cdram_for_textures) / 1048576.0, double(ls.used) / 1048576.0,
                         double(ls.reserved) / 1048576.0, double(lpddr_tex_bytes_ + got) / 1048576.0);
                    if (lpddr_spill_logs_ == 1) log_heap_layout("first LPDDR spill");
                }
            } else {
                RWARN_ONCE("gxm", "CDRAM is full: depth target fell back to LPDDR (%zu KiB)", size >> 10);
            }
            return record(p, 1);
        }
    }
    // CDRAM only (a fast_memory_only texture): its caller says what it does instead.
    if (!a && (heap != 0 || fallback)) RERROR("gxm", "out of %s memory for %zu KiB", heaps_[heap]->name(), size >> 10);
    return a;
}

void GxmDevice::free_now(Allocation a) {
    if (!a) return;
    if (a.kind == AllocKind::Texture) {
        texture_bytes_ -= a.size;
        if (a.heap == 1) lpddr_tex_bytes_ -= a.size;
    } else if (a.kind == AllocKind::Depth) {
        texture_bytes_ -= a.size;
        if (a.heap == 1) lpddr_depth_bytes_ -= a.size;
    } else if (a.kind == AllocKind::Buffer) {
        buffer_bytes_ -= a.size;
    }
    if (a.heap == 1) {
        std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
        heaps_[1]->free(a.ptr, a.size);
    } else {
        heaps_[a.heap]->free(a.ptr, a.size);
    }
}

void GxmDevice::retire(Allocation a, uint64_t scene) {
    if (!a) return;
    if (scene <= done_scene_ || (scene < scene_number_ && fence_done(scene))) free_now(a);
    else retired_.push(a, scene);
}

void GxmDevice::collect_retired() {
    retired_.collect([&](uint64_t scene) { return scene < scene_number_ && fence_done(scene); },
                     [&](Allocation a) { free_now(a); });
    while (!program_releases_.empty() && program_releases_.front().fence < scene_number_ &&
           fence_done(program_releases_.front().fence)) {
        release_programs(program_releases_.front());
        program_releases_.pop_front();
    }
}

uint8_t* GxmDevice::transient(size_t size) {
    size = align_up(size, 16);
    if (lost_ || !transient_mem_ || size > transient_mem_.size / 4) return nullptr;
    if (transient_head_ + size > transient_mem_.size) {
        // Wrap: what this frame wrote so far is fenced like a finished frame's.
        if (transient_head_ > transient_frame_start_)
            transient_frames_.push_back({{transient_frame_start_, transient_head_}, current_fence()});
        transient_head_ = transient_frame_start_ = 0;
        transient_wrap_epoch_++;
    }
    // Memory a draw in flight may still read is waited for (rare: 1 MiB holds several frames).
    const size_t lo = transient_head_, hi = transient_head_ + size;
    for (auto it = transient_frames_.begin(); it != transient_frames_.end();) {
        auto [range, fence] = *it;
        if (fence_done(fence)) {
            it = transient_frames_.erase(it);
            continue;
        }
        if (range.first < hi && lo < range.second) {
            // The caller must not be inside a draw it has begun: this may end the scene.
            double t0 = platform::now();
            if (fence >= scene_number_ && !end_scene()) return nullptr;
            while (!fence_done(fence) && fence <= ended_scenes_ && platform::now() - t0 < 5.0) sceKernelDelayThread(100);
            add_gpu_wait(platform::now() - t0);
            if (!fence_done(fence)) {
                // Still the GPU's: never handed out again.
                lose("transient memory a scene reads did not come free in 5 s");
                return nullptr;
            }
            it = transient_frames_.erase(it);
            continue;
        }
        ++it;
    }
    uint8_t* p = transient_mem_.ptr + transient_head_;
    transient_head_ += size;
    return p;
}

// --- textures --------------------------------------------------------------------------------

SceGxmRenderTarget* GxmDevice::render_target(int w, int h) {
    auto it = targets_.find({w, h});
    if (it != targets_.end()) return it->second;
    SceGxmRenderTargetParams p;
    std::memset(&p, 0, sizeof p);
    p.width = uint16_t(w);
    p.height = uint16_t(h);
    p.scenesPerFrame = 8;
    p.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    p.driverMemBlock = -1;
    SceGxmRenderTarget* rt = nullptr;
    int r = sceGxmCreateRenderTarget(&p, &rt);
    if (r < 0) {
        RERROR("gxm", "sceGxmCreateRenderTarget(%dx%d) failed: 0x%08x", w, h, unsigned(r));
        rt = nullptr;
    }
    targets_[{w, h}] = rt;
    return rt;
}

std::unique_ptr<Texture> GxmDevice::create_texture(const TextureDesc& desc, const void* data, size_t pitch) {
    static profile::Counter* const c_scope = profile::counter("gxm: create texture");
    profile::Scope scope_(c_scope);
    // An injected failure is no memory: what the reclaim handler gives back is tried (gfx/device.h).
    while (take_injected_texture_failure())
        if (desc.no_reclaim || !reclaim_memory(texture_memory_for(desc))) return nullptr;
    auto t = std::make_unique<GxmTexture>();
    t->desc = desc;
    const int w = std::max(1, desc.width), h = std::max(1, desc.height);
    t->is_pot = is_pow2(w) && is_pow2(h);
    if (w > kMaxSide || h > kMaxSide) {
        RERROR("gxm", "texture %dx%d is over GXM's %d limit", w, h, kMaxSide);
        return nullptr;
    }
    if (is_depth(desc.format)) {
        if (!desc.render_target) return nullptr;
        unsigned aw = align_up(unsigned(w), SCE_GXM_TILE_SIZEX), ah = align_up(unsigned(h), SCE_GXM_TILE_SIZEY);
        const size_t bpp = desc.format == Format::D16 ? 2 : 4;
        size_t bytes = bpp * aw * ah;
        const size_t align = std::max<size_t>(256, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT);
        // Sampled depth targets (shadow maps) are both ForceStored and texture-sampled every frame:
        // place them in CDRAM with LPDDR fallback while keeping transient unsampled 2D depth in LPDDR.
        const int heap = desc.sample_depth ? 0 : depth_heap_;
        t->mem = alloc(heap, bytes, align, heap == 0 && !desc.fast_memory_only, AllocKind::Depth, !desc.no_reclaim);
        if (!t->mem) return nullptr;
        SceGxmDepthStencilFormat f = desc.format == Format::D16 ? SCE_GXM_DEPTH_STENCIL_FORMAT_D16
                                   : desc.format == Format::D32F ? SCE_GXM_DEPTH_STENCIL_FORMAT_DF32
                                   : SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24;
        sceGxmDepthStencilSurfaceInit(&t->depth, f, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, aw, t->mem.ptr, nullptr);
        sceGxmDepthStencilSurfaceSetBackgroundDepth(&t->depth, 0.0f);
        t->is_depth_target = true;
        t->has_stencil = f == SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24;
        // Real SGX543 TPU outputs 1-component F32 for both X8U24_SD and F32_R (matching tex2D<float>);
        // F32_111R outputs 4-component F32, which mismatches 1-component tex2D<float> register layout.
        const SceGxmTextureFormat dtf = desc.format == Format::D16 ? SCE_GXM_TEXTURE_FORMAT_U16_111R
                                      : desc.format == Format::D32F ? SCE_GXM_TEXTURE_FORMAT_F32_R
                                      : SCE_GXM_TEXTURE_FORMAT_X8U24_SD;
        const int dtr = sceGxmTextureInitTiled(&t->tex, t->mem.ptr, dtf, unsigned(w), unsigned(h), 0);
        if (dtr >= 0) {
            t->tiled = true;
            t->tile_stride_px = aw;
            t->sampleable_depth = true;
        } else if (desc.sample_depth) {
            RERROR("gxm", "sceGxmTextureInitTiled(depth %dx%d, fmt %d) failed: 0x%08x", w, h, int(desc.format),
                   unsigned(dtr));
            return nullptr;
        }
        if (desc.sample_depth) {
            t->keep.keep = true;
            t->keep.keep_confirmed = true;
        }
        return t;
    }
    SceGxmTextureFormat tf;
    if (!texture_format(desc.format, tf)) {
        RERROR("gxm", "texture format %d has no GXM equivalent", int(desc.format));
        return nullptr;
    }
    if (desc.render_target) {
        if (is_paletted(desc.format)) {
            RERROR("gxm", "paletted format %d cannot be a render target", int(desc.format));
            return nullptr;
        }
        SceGxmColorFormat cf = SCE_GXM_COLOR_FORMAT_A8B8G8R8;
        size_t bpp = 4;
        size_t align_px = 32;
        if (desc.format == Format::R8) {
            cf = SCE_GXM_COLOR_FORMAT_U8_R;
            bpp = 1;
            align_px = 64;
        } else if (desc.format != Format::RGBA8 && desc.format != Format::RGBA8_SRGB && desc.format != Format::RGBX8) {
            RWARN("gxm", "render target format %d drawn as RGBA8", int(desc.format));
            t->desc.format = Format::RGBA8;
            tf = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
        }
        // Tiled 32x32 render targets match SGX543's tile rasterizer (contiguous burst stores and 2D texture cache
        // locality). sceGxmTextureInitTiled assumes tile stride = align_up(w, 32), so use tiled whenever that matches
        // the colour surface's stride alignment (always true for 32bpp, and for R8 when align_up(w, 32) % 64 == 0).
        const size_t tile_stride = align_up(size_t(w), SCE_GXM_TILE_SIZEX);
        const size_t tile_h = align_up(size_t(h), SCE_GXM_TILE_SIZEY);
        bool made_tiled = false;
        if ((tile_stride % align_px) == 0) {
            const size_t bytes = tile_stride * tile_h * bpp;
            t->mem = alloc_texture_memory(bytes, 256, desc.fast_memory_only, desc.no_reclaim);
            if (!t->mem) return nullptr;
            int sr = sceGxmColorSurfaceInit(&t->color, cf, SCE_GXM_COLOR_SURFACE_TILED, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                            SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h),
                                            unsigned(tile_stride), t->mem.ptr);
            int tr = sr >= 0 ? sceGxmTextureInitTiled(&t->tex, t->mem.ptr, tf, unsigned(w), unsigned(h), 0) : -1;
            if (sr >= 0 && tr >= 0) {
                t->tiled = true;
                t->tile_stride_px = tile_stride;
                t->stride = 0;
                made_tiled = true;
            } else {
                RWARN("gxm", "tiled RT %dx%d (fmt %d) refused (sr=0x%08x tr=0x%08x); falling back to linear", w, h,
                      int(t->desc.format), unsigned(sr), unsigned(tr));
                free_now(t->mem);
                t->mem = Allocation();
            }
        }
        if (!made_tiled) {
            size_t stride_px = align_up(size_t(w), align_px);
            t->stride = stride_px * bpp;
            t->mem = alloc_texture_memory(t->stride * size_t(h), 256, desc.fast_memory_only, desc.no_reclaim);
            if (!t->mem) return nullptr;
            int sr = sceGxmColorSurfaceInit(&t->color, cf, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                            SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h),
                                            unsigned(stride_px), t->mem.ptr);
            if (sr < 0) {
                RERROR("gxm", "sceGxmColorSurfaceInit(%dx%d, format %d) failed: 0x%08x", w, h, int(t->desc.format),
                       unsigned(sr));
                return nullptr;
            }
            int tr = sceGxmTextureInitLinearStrided(&t->tex, t->mem.ptr, tf, unsigned(w), unsigned(h), unsigned(t->stride));
            if (tr < 0) {
                RERROR("gxm", "sceGxmTextureInitLinearStrided(%dx%d, stride %zu) failed: 0x%08x", w, h, t->stride,
                       unsigned(tr));
                return nullptr;
            }
            t->linear_strided = true;
        }
        t->is_color_target = true;
        t->needs_init_clear = (data == nullptr);
        if (!render_target(w, h)) return nullptr;
    } else if (is_paletted(desc.format)) {
        if (desc.mips != 1 || desc.width <= 0 || desc.height <= 0) {
            RERROR("gxm", "paletted texture %dx%d (mips %d) requires valid size and mips == 1", desc.width, desc.height,
                   desc.mips);
            return nullptr;
        }
        // Single GPU buffer: [64B-aligned RGBA8 palette | 64B-aligned texel indices].
        // Both P4 (64B) and P8 (1024B) palette sizes are multiples of SCE_GXM_PALETTE_ALIGNMENT (64)
        // and SCE_GXM_TEXTURE_ALIGNMENT (16).
        const size_t pal_bytes = palette_bytes(desc.format);
        t->texel_offset = pal_bytes;
        t->levels = 1;
        if (desc.format == Format::P8 && t->is_pot && w >= 8 && h >= 8) {
            t->swizzled = true;
            t->stride = 0;
            const size_t bytes = pal_bytes + size_t(w) * size_t(h);
            t->mem = alloc_texture_memory(bytes, SCE_GXM_PALETTE_ALIGNMENT, desc.fast_memory_only, desc.no_reclaim);
            if (!t->mem) return nullptr;
            const int tr = sceGxmTextureInitSwizzled(&t->tex, t->mem.ptr + t->texel_offset, tf, unsigned(w),
                                                     unsigned(h), 0);
            if (tr < 0) {
                RERROR("gxm", "sceGxmTextureInitSwizzled(P8 %dx%d) failed: 0x%08x", w, h, unsigned(tr));
                return nullptr;
            }
        } else {
            // NPOT P8, small POT P8 (< 8), and all P4: linear strided with 8-byte aligned row stride.
            t->swizzled = false;
            t->linear_strided = true;
            t->stride = align_up(row_pitch(desc.format, w), 8);
            const size_t bytes = pal_bytes + t->stride * size_t(h);
            t->mem = alloc_texture_memory(bytes, SCE_GXM_PALETTE_ALIGNMENT, desc.fast_memory_only, desc.no_reclaim);
            if (!t->mem) return nullptr;
            const int tr = sceGxmTextureInitLinearStrided(&t->tex, t->mem.ptr + t->texel_offset, tf, unsigned(w),
                                                          unsigned(h), unsigned(t->stride));
            if (tr < 0) {
                RERROR("gxm", "sceGxmTextureInitLinearStrided(fmt %d %dx%d, stride %zu) failed: 0x%08x",
                       int(desc.format), w, h, t->stride, unsigned(tr));
                return nullptr;
            }
        }
        const int pr = sceGxmTextureSetPalette(&t->tex, t->mem.ptr);
        if (pr < 0) {
            RERROR("gxm", "sceGxmTextureSetPalette(%dx%d, fmt %d) failed: 0x%08x", w, h, int(desc.format), unsigned(pr));
            return nullptr;
        }
        if (!t->linear_strided) sceGxmTextureSetMinFilter(&t->tex, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&t->tex, SCE_GXM_TEXTURE_FILTER_POINT);
    } else if (is_block(desc.format)) {
        // UBC formats are read swizzled; GXM's swizzle needs power-of-two sides.
        if (!is_pow2(w) || !is_pow2(h)) {
            RERROR("gxm", "block-compressed texture %dx%d isn't a power of two: not supported", w, h);
            return nullptr;
        }
        t->swizzled = true;
        t->levels = gxm::chain_levels(w, h, desc.mips);
        t->mem = alloc_texture_memory(gxm::chain_bytes(w, h, t->levels, true, format_bytes(desc.format)),
                                      SCE_GXM_TEXTURE_ALIGNMENT, desc.fast_memory_only, desc.no_reclaim);
        if (!t->mem) return nullptr;
        sceGxmTextureInitSwizzled(&t->tex, t->mem.ptr, tf, unsigned(w), unsigned(h), 0);
    } else if (t->is_pot && w >= 8 && h >= 8) {
        // Morton-swizzled POT uncompressed textures (LUTs, SDF font atlases, UI/sprite sheets):
        // dramatically better 2D SGX543 texture cache locality than linear strided rows.
        t->swizzled = true;
        t->stride = 0;
        t->levels = gxm::chain_levels(w, h, desc.mips);
        t->mem = alloc_texture_memory(gxm::chain_bytes(w, h, t->levels, false, format_bytes(desc.format)),
                                      SCE_GXM_TEXTURE_ALIGNMENT, desc.fast_memory_only, desc.no_reclaim);
        if (!t->mem) return nullptr;
        sceGxmTextureInitSwizzled(&t->tex, t->mem.ptr, tf, unsigned(w), unsigned(h), 0);
    } else {
        // Linear: rows padded to 8 texels, which is the stride GXM assumes for linear textures.
        t->stride = align_up(size_t(w), 8) * format_bytes(desc.format);
        t->mem = alloc_texture_memory(t->stride * size_t(h), SCE_GXM_TEXTURE_ALIGNMENT, desc.fast_memory_only,
                                      desc.no_reclaim);
        if (!t->mem) return nullptr;
        sceGxmTextureInitLinear(&t->tex, t->mem.ptr, tf, unsigned(w), unsigned(h), 0);
    }
    // Mip chains: swizzled textures (powers of two) hold the levels the data carries, as GXM lays them out
    // (gxm_mips.h); GXM samples them once they're written (update_texture). Linear and tiled ones hold mip 0 only.
    if (desc.mips > 1 && !t->swizzled) {
        RLOG_ONCE("gxm", "textures whose sides aren't powers of two are made with mip 0 only");
        t->desc.mips = 1;
    }
    if (data) update_texture(t.get(), 0, data, pitch);
    return t;
}

std::unique_ptr<Texture> GxmDevice::create_cubemap(const TextureDesc& desc, const CubeReader& read) {
    static profile::Counter* const c_scope = profile::counter("gxm: create cubemap");
    profile::Scope scope_(c_scope);
    const int side = desc.width;
    if (side <= 0 || side != desc.height || side > kMaxSide || desc.mips < 1 || desc.render_target ||
        is_depth(desc.format) || is_paletted(desc.format) || !texture_supported(desc) || !read)
        return nullptr;
    if (!is_pow2(side)) {
        RERROR("gxm", "cubemap %dx%d isn't a power of two: not supported", side, side);
        return nullptr;
    }
    SceGxmTextureFormat tf;
    if (!texture_format(desc.format, tf)) return nullptr;
    const bool blk = is_block(desc.format);
    const size_t bb = format_bytes(desc.format);
    const int levels = gxm::chain_levels(side, side, desc.mips);
    const size_t face_align = gxm::cube_face_align(side, levels, blk, bb);
    const size_t face_stride = gxm::cube_face_stride(side, levels, blk, bb);
    const size_t total_bytes = gxm::cube_bytes(side, levels, blk, bb);
    const size_t mem_align = std::max<size_t>(SCE_GXM_TEXTURE_ALIGNMENT, face_align);
    while (take_injected_texture_failure())
        if (desc.no_reclaim || !reclaim_memory(total_bytes)) return nullptr;

    auto t = std::make_unique<GxmTexture>();
    t->desc = desc;
    t->desc.mips = levels;
    t->is_pot = true;
    t->is_cube = true;
    t->swizzled = true;
    t->levels = levels;
    t->sampled_levels = levels;
    t->mem = alloc_texture_memory(total_bytes, mem_align, desc.fast_memory_only, desc.no_reclaim);
    if (!t->mem) return nullptr;

    // A non-mipmapped cubemap passes mipCount = 0 (stored as 0xF in GXM) so faces pack without
    // full-pyramid or 2048-byte padding. A mipmapped cubemap passes levels (stored as levels - 1),
    // which lays out every face for the full mip pyramid aligned to face_align.
    const unsigned mip_arg = levels > 1 ? unsigned(levels) : 0u;
    const int tr = sceGxmTextureInitCube(&t->tex, t->mem.ptr, tf, unsigned(side), unsigned(side), mip_arg);
    if (tr < 0) {
        RERROR("gxm", "sceGxmTextureInitCube(%dx%d, fmt %d, mips %d) failed: 0x%08x", side, side, int(desc.format),
               levels, unsigned(tr));
        return nullptr;
    }

    const size_t populated_face_bytes = gxm::chain_bytes(side, side, levels, blk, bb);
    std::vector<uint8_t> pixels;
    for (int face = 0; face < 6; ++face) {
        const size_t face_base = size_t(face) * face_stride;
        for (int mip = 0; mip < levels; ++mip) {
            const int mip_side = std::max(1, side >> mip);
            if (!read(face, mip, pixels) || pixels.size() != image_size(desc.format, mip_side, mip_side))
                return nullptr;
            uint32_t ew = 0, eh = 0;
            gxm::level_elements(side, side, mip, blk, ew, eh);
            const size_t dst_off = gxm::cube_level_offset(side, levels, face, mip, blk, bb);
            gxm::swizzle_blocks(t->mem.ptr + dst_off, pixels.data(), ew, eh, size_t(ew) * bb, bb);
        }
        if (populated_face_bytes < face_stride)
            std::memset(t->mem.ptr + face_base + populated_face_bytes, 0, face_stride - populated_face_bytes);
    }
    t->written = levels >= 32 ? ~uint32_t(0) : ((uint32_t(1) << levels) - 1u);
    return t;
}

void GxmDevice::update_texture(Texture* tex, int mip, const void* data, size_t pitch) {
    static profile::Counter* const c_scope = profile::counter("gxm: update texture");
    profile::Scope scope_(c_scope);
    auto* t = static_cast<GxmTexture*>(tex);
    if (!t || !data || t->is_cube || mip < 0 || mip >= t->levels || !t->mem) return;
    const int w = std::max(1, t->desc.width), h = std::max(1, t->desc.height);
    // Draws in flight may still read the old texels. An upload writes the whole of mip 0, so, as update_buffer
    // does, it can go to fresh memory, the old memory retired behind the last scene that read it: the texture's
    // descriptor points at the new texels for later draws, the draws already recorded keep the old ones (what they
    // saw when they were made), and the CPU doesn't wait for the GPU. A texture changed every frame (Texture2D.Apply
    // in an Update) otherwise drains the GPU each time. Only when it's cheap (gxm::may_rename_upload): not a render
    // target (their surfaces point at the memory), at most kRenameFrameBytes a frame, and only inside a shared CDRAM
    // block the heap already has (no new kernel block, no LPDDR, no eviction). Otherwise it waits, as before.
    constexpr size_t kRenameFrameBytes = size_t(4) << 20;
    if (t->last_use && !fence_done(t->last_use)) {
        // Fresh memory holds only the level written: wait only if other written mip levels would be lost.
        const bool target = t->is_color_target || t->is_depth_target || t->tiled ||
                            gxm::rename_would_lose_mips(t->levels, mip, t->written);
        const size_t align = t->texel_offset ? SCE_GXM_PALETTE_ALIGNMENT : SCE_GXM_TEXTURE_ALIGNMENT;
        if (gxm::may_rename_upload(target, t->mem.size, renamed_frame_bytes_, kRenameFrameBytes,
                                   heaps_[0]->can_fit_shared(t->mem.size, align, /*include_reserve=*/false))) {
            Allocation fresh = alloc(0, t->mem.size, align, false, AllocKind::Texture, false);
            if (fresh) {
                sceGxmTextureSetData(&t->tex, fresh.ptr + t->texel_offset);
                if (t->texel_offset) sceGxmTextureSetPalette(&t->tex, fresh.ptr);
                // The units it is bound to hold the old descriptor: the next draw binds it again.
                for (int s = 0; s < 2; s++) {
                    bool cleared = false;
                    for (int u = 0; u < kSlots; u++) {
                        if (state_cache_.tex[s][u] == t) {
                            state_cache_.tex[s][u] = nullptr;
                            cleared = true;
                        }
                    }
                    if (cleared) state_cache_.draw.invalidate_textures_stage(s);
                }
                retire(t->mem, t->last_use);
                t->mem = fresh;
                t->last_use = 0;
                t->last_write = 0;
                renamed_frame_bytes_ += fresh.size;
                if (counters().texture_renames++ == 0)
                    RLOG("gxm", "texture upload while draws in flight read it (%dx%d): fresh memory, no wait", w, h);
            }
        }
        if (t->last_use && counters().texture_rename_waits++ == 0)
            RLOG("gxm", "texture upload while draws in flight read it (%dx%d, %zu KiB): no fresh CDRAM in a shared "
                 "block or over this frame's cap; waits for the GPU", w, h, t->mem.size >> 10);
    }
    // Otherwise wait for the last scene that could read it.
    if (t->last_use && !fence_done(t->last_use) && (!finish() || !fence_done(t->last_use))) {
        RERROR("gxm", "texture upload dropped: the GPU may still read the texture");
        return;
    }
    t->clear_known = false;
    if (mip == 0) t->needs_init_clear = false;
    if (t == scene_color_) opaque_.reset();
    const auto* src = static_cast<const uint8_t*>(data);
    if (is_paletted(t->desc.format)) {
        const size_t pal_bytes = palette_bytes(t->desc.format);
        std::memcpy(t->mem.ptr, src, pal_bytes);
        const uint8_t* idx_src = src + pal_bytes;
        uint8_t* texel_dst = t->mem.ptr + t->texel_offset;
        if (t->swizzled) {
            const size_t in_pitch = pitch ? pitch : size_t(w);
            gxm::swizzle_blocks(texel_dst, idx_src, uint32_t(w), uint32_t(h), in_pitch, 1);
            mark_written(t, 0);
            return;
        }
        const size_t row = row_pitch(t->desc.format, w);
        const size_t in_pitch = pitch ? pitch : row;
        const size_t pad = t->stride > row ? t->stride - row : 0;
        if (in_pitch == t->stride && pad == 0) {
            std::memcpy(texel_dst, idx_src, t->stride * size_t(h));
        } else {
            for (int y = 0; y < h; y++) {
                uint8_t* dst_row = texel_dst + size_t(y) * t->stride;
                std::memcpy(dst_row, idx_src + size_t(y) * in_pitch, row);
                if (pad) std::memset(dst_row + row, 0, pad);
            }
        }
        return;
    }
    if (t->swizzled) {
        // 4x4 BC blocks or POT pixels in GXM's Morton swizzled order, staged per 8x8 tile in L1 cache so writes
        // to uncached CDRAM are sequential bursts instead of scattered byte/word copies. Level `mip` of a chain
        // follows the larger ones (gxm_mips.h).
        const size_t bb = format_bytes(t->desc.format);
        const bool blk = is_block(t->desc.format);
        uint32_t ew, eh;
        gxm::level_elements(w, h, mip, blk, ew, eh);
        const size_t row = pitch ? pitch : size_t(ew) * bb;
        gxm::swizzle_blocks(t->mem.ptr + gxm::level_offset(w, h, mip, blk, bb), src, ew, eh, row, bb);
        mark_written(t, mip);
        return;
    }
    const size_t bpp = format_bytes(t->desc.format);
    const size_t row = size_t(w) * bpp;
    const size_t in_pitch = pitch ? pitch : row;
    if (t->tiled) {
        const size_t tiles_per_row = t->tile_stride_px >> 5;
        for (int y = 0; y < h; y++) {
            const size_t ty = size_t(y) >> 5;
            const size_t ly = size_t(y) & 31u;
            const uint8_t* srow = src + size_t(y) * in_pitch;
            for (int x = 0; x < w; ) {
                const size_t tx = size_t(x) >> 5;
                const size_t lx = size_t(x) & 31u;
                const size_t run = std::min(size_t(w - x), size_t(32u - lx));
                const size_t tile_idx = ty * tiles_per_row + tx;
                uint8_t* dst = t->mem.ptr + (tile_idx * 1024u + ly * 32u + lx) * bpp;
                std::memcpy(dst, srow + size_t(x) * bpp, run * bpp);
                x += int(run);
            }
        }
        return;
    }
    if (in_pitch == t->stride && row == t->stride) {
        std::memcpy(t->mem.ptr, src, t->stride * size_t(h));
    } else {
        for (int y = 0; y < h; y++) std::memcpy(t->mem.ptr + size_t(y) * t->stride, src + size_t(y) * in_pitch, row);
    }
}

void GxmDevice::copy_bench() {
    const size_t n = size_t(4) << 20;
    Allocation cd = alloc(0, n, SCE_GXM_TEXTURE_ALIGNMENT, false, AllocKind::Texture, false);
    Allocation lp = alloc(1, n, 4096, false, AllocKind::Buffer);
    if (!cd || !lp) {
        RWARN("gxm", "copy bench: no device memory");
        free_now(cd);
        free_now(lp);
        return;
    }
    std::vector<uint8_t> a(n), b(n);
    auto fill = [&](uint8_t* p, uint32_t seed) {
        for (size_t i = 0; i < n; i += 4) {
            const uint32_t v = uint32_t(i) * 2654435761u + seed;
            std::memcpy(p + i, &v, 4);
        }
    };
    auto run = [&](const char* what, auto&& fn) {
        for (int pass = 0; pass < 2; pass++) {
            const double t0 = platform::now();
            fn();
            const double ms = (platform::now() - t0) * 1000.0;
            RLOG("gxm", "copy bench: %-44s pass %d %7.2f ms (%5.0f MB/s)", what, pass, ms, double(n) / 1e3 / ms);
        }
    };
    fill(a.data(), 1);
    run("memcpy heap -> heap", [&] { std::memcpy(b.data(), a.data(), n); });
    run("memcpy heap -> CDRAM", [&] { std::memcpy(cd.ptr, a.data(), n); });
    run("sceClibMemcpy heap -> CDRAM", [&] { sceClibMemcpy(cd.ptr, a.data(), SceSize(n)); });
    run("memcpy heap -> LPDDR uncached", [&] { std::memcpy(lp.ptr, a.data(), n); });
    run("memcpy LPDDR uncached -> CDRAM", [&] { std::memcpy(cd.ptr, lp.ptr, n); });
    run("memcpy CDRAM -> heap", [&] { std::memcpy(b.data(), cd.ptr, n); });
    run("swizzle DXT1 4096x2048 heap -> CDRAM", [&] { gxm::swizzle_blocks(cd.ptr, a.data(), 1024, 512, 1024 * 8, 8); });
    run("swizzle DXT1 4096x2048 heap -> heap", [&] { gxm::swizzle_blocks(b.data(), a.data(), 1024, 512, 1024 * 8, 8); });
    run("swizzle DXT5 2048x2048 heap -> CDRAM", [&] { gxm::swizzle_blocks(cd.ptr, a.data(), 512, 512, 512 * 16, 16); });
    // DMA: from the cached heap just written (its lines may still be dirty in the caches), and from uncached LPDDR.
    for (int k = 0; k < 2; k++) {
        fill(a.data(), 7 + uint32_t(k));
        std::memset(cd.ptr, 0, n);
        const double t0 = platform::now();
        const int r = sceDmacMemcpy(cd.ptr, a.data(), SceSize(n));
        const double ms = (platform::now() - t0) * 1000.0;
        const bool same = std::memcmp(cd.ptr, a.data(), n) == 0;
        RLOG("gxm", "copy bench: sceDmacMemcpy heap -> CDRAM (fresh write) %7.2f ms (%5.0f MB/s) r=0x%08x %s", ms,
             double(n) / 1e3 / ms, unsigned(r), same ? "same bytes" : "DIFFERENT bytes");
    }
    {
        std::memcpy(lp.ptr, a.data(), n);
        std::memset(cd.ptr, 0, n);
        const double t0 = platform::now();
        const int r = sceDmacMemcpy(cd.ptr, lp.ptr, SceSize(n));
        const double ms = (platform::now() - t0) * 1000.0;
        const bool same = std::memcmp(cd.ptr, a.data(), n) == 0;
        RLOG("gxm", "copy bench: sceDmacMemcpy LPDDR -> CDRAM %7.2f ms (%5.0f MB/s) r=0x%08x %s", ms,
             double(n) / 1e3 / ms, unsigned(r), same ? "same bytes" : "DIFFERENT bytes");
    }
    {
        const double t0 = platform::now();
        const int r = sceDmacMemcpy(cd.ptr, a.data(), SceSize(1) << 20);
        const double ms = (platform::now() - t0) * 1000.0;
        RLOG("gxm", "copy bench: sceDmacMemcpy heap -> CDRAM 1 MiB %7.2f ms r=0x%08x", ms, unsigned(r));
    }
    RLOG("gxm", "copy bench: heap buffer at %p, CDRAM at %p, LPDDR at %p", static_cast<void*>(a.data()),
         static_cast<void*>(cd.ptr), static_cast<void*>(lp.ptr));
    free_now(cd);
    free_now(lp);
}

// A staged texture image's memory: a main-memory block of its own, uncached, so nothing of it waits in the CPU's
// caches and the DMA engine copies it into CDRAM at about 700 MB/s (sceDmacMemcpy from the cached C heap runs at
// about 320 MB/s, memcpy at about 240). It comes from the kernel's free user memory, not the C heap.
class GxmStagedImage final : public DeviceImage {
public:
    static std::unique_ptr<GxmStagedImage> make(size_t size) {
        const size_t bytes = align_up(std::max<size_t>(size, 1), 4096);
        // The kernel's user memory keeps kStagingKernelFloor free: the GC heap and LPDDR blocks grow into it.
        constexpr size_t kStagingKernelFloor = size_t(48) << 20;
        // Ask the kernel only: this runs on the read-ahead worker, and gxm::free_memory() also reads the device's
        // stats, which the main thread changes while it draws.
        SceKernelFreeMemorySizeInfo fm;
        std::memset(&fm, 0, sizeof fm);
        fm.size = sizeof fm;
        if (sceKernelGetFreeMemorySize(&fm) < 0) return nullptr;
        if (gxm::clamp_kernel_free_bytes(uint32_t(fm.size_user)) < bytes + kStagingKernelFloor) return nullptr;
        const SceUID uid = sceKernelAllocMemBlock("radical_tex_stage", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                                  SceSize(bytes), nullptr);
        if (uid < 0) return nullptr;
        void* base = nullptr;
        if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
            sceKernelFreeMemBlock(uid);
            return nullptr;
        }
        auto img = std::unique_ptr<GxmStagedImage>(new GxmStagedImage());
        img->uid_ = uid;
        img->data_ = static_cast<uint8_t*>(base);
        img->size_ = size;
        return img;
    }
    ~GxmStagedImage() override {
        if (uid_ >= 0) sceKernelFreeMemBlock(uid_);
    }
    uint8_t* bytes() { return data_; }

private:
    GxmStagedImage() = default;
    SceUID uid_ = -1;
};

// Temporary CPU-readable/writable CDRAM scratch block for decoding large textures when C-heap headroom is low.
// Not GPU-mapped (CPU writes LZ4 output and reads it during texture upload, then releases it immediately).
class GxmDecodeScratch final : public DeviceImage {
public:
    static std::unique_ptr<GxmDecodeScratch> make(size_t size, size_t kernel_cdram_free) {
        if (!size) return nullptr;
        const size_t aligned = align_up(size, 256 * 1024);
        if (aligned < size) return nullptr;
        // Keep a small CDRAM reserve so temporary decode scratch never starves immediate GPU texture allocations.
        constexpr size_t kScratchCdramFloor = size_t(2) << 20;
        if (kernel_cdram_free != SIZE_MAX &&
            (kernel_cdram_free < kScratchCdramFloor || kernel_cdram_free - kScratchCdramFloor < aligned))
            return nullptr;
        const SceUID uid = sceKernelAllocMemBlock("radical_tex_scratch", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                                  SceSize(aligned), nullptr);
        if (uid < 0) return nullptr;
        void* base = nullptr;
        if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
            sceKernelFreeMemBlock(uid);
            return nullptr;
        }
        auto img = std::unique_ptr<GxmDecodeScratch>(new GxmDecodeScratch());
        img->uid_ = uid;
        img->data_ = static_cast<uint8_t*>(base);
        img->size_ = size;
        return img;
    }
    ~GxmDecodeScratch() override {
        if (uid_ >= 0) sceKernelFreeMemBlock(uid_);
    }

private:
    GxmDecodeScratch() = default;
    SceUID uid_ = -1;
};

std::unique_ptr<DeviceImage> GxmDevice::alloc_texture_decode_scratch(size_t bytes) {
    if (lost_ || !bytes) return nullptr;
    return GxmDecodeScratch::make(bytes, query_kernel_cdram_free());
}

// A swizzled texture's levels as create_texture lays them out (gxm_image.h). Linear ones are copied row by row into
// their padded stride as they are (update_texture), which is already a plain copy: they have no image.
std::unique_ptr<DeviceImage> GxmDevice::device_image(const TextureDesc& d, const uint8_t* chain, size_t chain_bytes,
                                                     DeviceImageInput input) {
    if (d.render_target || is_depth(d.format) || d.width > kMaxSide || d.height > kMaxSide) return nullptr;
    SceGxmTextureFormat tf;
    if (!texture_format(d.format, tf)) return nullptr;
    const int w = std::max(1, d.width), h = std::max(1, d.height), mips = std::max(1, d.mips);
    if (input == DeviceImageInput::GxmSwizzled) {
        if (!is_block(d.format)) return nullptr;
        const size_t bytes = gxm::swizzled_image_bytes(w, h, mips, true, format_bytes(d.format));
        if (!bytes || chain_bytes < bytes) return nullptr;
        std::unique_ptr<GxmStagedImage> img = GxmStagedImage::make(bytes);
        if (!img || !gxm::write_preswizzled_image(img->bytes(), bytes, w, h, mips, true, format_bytes(d.format), chain,
                                                  chain_bytes))
            return nullptr;
        return img;
    }
    if (is_paletted(d.format)) {
        const size_t pal_bytes = palette_bytes(d.format);
        const size_t bytes = gxm::paletted_swizzled_image_bytes(w, h, mips, pal_bytes, format_bytes(d.format));
        if (!bytes || chain_bytes < bytes) return nullptr;
        std::unique_ptr<GxmStagedImage> img = GxmStagedImage::make(bytes);
        if (!img || !gxm::write_paletted_swizzled_image(img->bytes(), bytes, w, h, mips, pal_bytes,
                                                        format_bytes(d.format), chain, chain_bytes))
            return nullptr;
        return img;
    }
    const bool blk = is_block(d.format);
    const size_t bytes = gxm::swizzled_image_bytes(w, h, mips, blk, format_bytes(d.format));
    if (!bytes || chain_bytes < bytes) return nullptr;
    std::unique_ptr<GxmStagedImage> img = GxmStagedImage::make(bytes);
    if (!img || !gxm::write_swizzled_image(img->bytes(), bytes, w, h, mips, blk, format_bytes(d.format), chain,
                                           chain_bytes))
        return nullptr;
    return img;
}

bool GxmDevice::upload_device_image(Texture* tex, const DeviceImage& img) {
    const uint8_t* image = img.data();
    const size_t size = img.size();
    static profile::Counter* const c_scope = profile::counter("gxm: upload texture image");
    profile::Scope scope_(c_scope);
    auto* t = static_cast<GxmTexture*>(tex);
    if (!t || !image || !t->mem || !t->swizzled || t->is_color_target || t->is_depth_target) return false;
    const int w = std::max(1, t->desc.width), h = std::max(1, t->desc.height);
    const bool blk = is_block(t->desc.format);
    const size_t expected = t->texel_offset + gxm::chain_bytes(w, h, t->levels, blk, format_bytes(t->desc.format));
    if (size != expected || size > t->mem.size) return false;
    // A texture made just now has no draws; one a draw in flight still reads is waited for, as update_texture does
    // when it can't rename.
    if (t->last_use && !fence_done(t->last_use) && (!finish() || !fence_done(t->last_use))) {
        RERROR("gxm", "texture image upload dropped: the GPU may still read the texture");
        return false;
    }
    copy_to_device(t->mem.ptr, image, size);
    for (int l = 0; l < t->levels; l++) mark_written(t, l);
    return true;
}

// GXM samples the levels written from 0 on, without a gap: a chain whose smaller levels were never written (a
// texture made with mips whose data has mip 0 only) is sampled from mip 0 alone, as before chains were uploaded.
void GxmDevice::mark_written(GxmTexture* t, int mip) {
    t->clear_known = false;
    t->written |= 1u << unsigned(mip);
    int n = 0;
    while (n < t->levels && (t->written >> unsigned(n)) & 1u) n++;
    n = std::max(1, n);
    if (n == t->sampled_levels) return;
    sceGxmTextureSetMipmapCount(&t->tex, unsigned(n));
    t->sampled_levels = n;
    // The units it is bound to hold the old descriptor: the next draw binds it again.
    for (int s = 0; s < 2; s++) {
        bool cleared = false;
        for (int u = 0; u < kSlots; u++) {
            if (state_cache_.tex[s][u] == t) {
                state_cache_.tex[s][u] = nullptr;
                cleared = true;
            }
        }
        if (cleared) state_cache_.draw.invalidate_textures_stage(s);
    }
}

// Mips the data doesn't carry aren't made on the Vita at run time (a chain is uploaded as the data has it, or made
// ahead of time): the texture keeps sampling the levels written.
void GxmDevice::generate_mips(Texture*) {}

// --- buffers ---------------------------------------------------------------------------------

std::unique_ptr<Buffer> GxmDevice::create_buffer(BufferKind kind, size_t size, const void* data, BufferUsage usage) {
    auto b = std::make_unique<GxmBuffer>();
    b->kind = kind;
    b->usage = usage;
    b->size = align_up(std::max<size_t>(size, 16), 16);
    b->mem = alloc(1, b->size, 16, false, AllocKind::Buffer);
    if (!b->mem) return nullptr;
    b->base = b->mem.ptr;
    // Buffers are written (here, or via write_buffer/update_buffer) before any draw reads them;
    // skipping the whole-buffer memset of uncached LPDDR avoids ~7 ms per 4 MiB ring on the Vita.
    if (data) {
        std::memcpy(b->mem.ptr, data, size);
        if (b->size > size) {
            const double t0 = platform::now();
            std::memset(b->mem.ptr + size, 0, b->size - size);
            if (!profile::excluding()) g_clear_seconds += platform::now() - t0;
        }
    }
    counters().buffers_created++;
    counters().buffers_live[int(kind)]++;
    counters().buffer_bytes_live[int(kind)] += int64_t(b->size);
    b->counted = true;
    return b;
}

bool GxmDevice::update_buffer(Buffer* buf, const void* data, size_t size) {
    auto* b = static_cast<GxmBuffer*>(buf);
    if (!b || !data || !size || size > b->size) return false;
    if (take_injected_buffer_update_failure()) return false;
    // Earlier draws keep what they read: the new contents go to fresh transient memory.
    if (uint8_t* p = transient(size)) {
        std::memcpy(p, data, size);
        b->base = p;
    } else {
        if (b->last_use && !fence_done(b->last_use)) {
            Allocation fresh = alloc(1, b->size, 16, false, AllocKind::Buffer);
            if (!fresh) return false;
            retire(b->mem, b->last_use);
            b->mem = fresh;
            b->last_use = 0;
        }
        if (!b->mem) return false;
        std::memcpy(b->mem.ptr, data, size);
        b->base = b->mem.ptr;
    }
    counters().buffer_writes++;
    counters().buffer_write_bytes += size;
    return true;
}

uint8_t* GxmDevice::map_ring_write(Buffer* buf, size_t offset, size_t size) {
    auto* b = static_cast<GxmBuffer*>(buf);
    if (!b || !b->mem || b->usage != BufferUsage::Static || !size || offset >= b->size ||
        size > b->size - offset) return nullptr;
    // Uncached LPDDR. Static ring writes never rename the backing allocation.
    b->base = b->mem.ptr;
    return b->mem.ptr + offset;
}

void GxmDevice::unmap_ring_write(Buffer*, size_t size) {
    counters().buffer_writes++;
    counters().buffer_write_bytes += size;
}

bool GxmDevice::write_buffer(Buffer* buf, size_t offset, const void* data, size_t size) {
    auto* b = static_cast<GxmBuffer*>(buf);
    if (!b || !data || !size || offset >= b->size || size > b->size - offset) return false;
    if (b->usage == BufferUsage::Dynamic && offset == 0 && b->last_use && !fence_done(b->last_use)) {
        // Starting over while draws in flight still read the old contents: new memory.
        Allocation fresh = alloc(1, b->size, 16, false, AllocKind::Buffer);
        if (!fresh) return false;
        retire(b->mem, b->last_use);
        b->mem = fresh;
        b->last_use = 0;
    }
    if (!b->mem) return false;
    b->base = b->mem.ptr;
    std::memcpy(b->mem.ptr + offset, data, size);
    counters().buffer_writes++;
    counters().buffer_write_bytes += size;
    return true;
}

// --- fences ----------------------------------------------------------------------------------

uint64_t GxmDevice::insert_fence() {
    // After every command so far: the scene in progress, or the last one ended. A lost device
    // gives a fence that never passes, so nothing it may still use is reused.
    return lost_ ? kNeverFence : current_fence();
}

bool GxmDevice::fence_done(uint64_t fence) {
    if (fence <= done_scene_) return true;
    if (fence > ended_scenes_) return false;  // not even submitted (or never: a lost device)
    uint32_t word = *fence_word_;
    // Acquire barrier on ARMv7 so subsequent CPU reads/writes to memory the GPU finished with
    // cannot reorder ahead of observing the notification word.
    std::atomic_thread_fence(std::memory_order_acquire);
    // The word holds the low 32 bits of the last finished scene's number.
    uint64_t done = (ended_scenes_ & ~uint64_t(0xffffffffu)) | word;
    if (done > ended_scenes_) done -= uint64_t(1) << 32;
    if (done > done_scene_) done_scene_ = done;
    return fence <= done_scene_;
}

bool GxmDevice::wait_fence(uint64_t fence) {
    if (fence_done(fence)) return true;
    // The scene in progress isn't waited for: ending it here would lose its depth (GXM keeps
    // colour across scenes, not depth).
    if (fence > ended_scenes_) return false;
    const double t0 = platform::now();
    while (!fence_done(fence) && platform::now() - t0 < 5.0) sceKernelDelayThread(100);
    add_gpu_wait(platform::now() - t0);
    return fence_done(fence);
}

size_t GxmDevice::texture_memory_for(const TextureDesc& d) {
    // As create_texture allocates it, and as GxmHeap::alloc rounds that (16 bytes; a dedicated
    // block in whole granules from half a block up).
    const size_t w = size_t(std::max(1, d.width)), h = size_t(std::max(1, d.height));
    size_t bytes;
    if (d.render_target && !is_depth(d.format)) {
        const bool is_r8 = d.format == Format::R8;
        const size_t align_px = is_r8 ? size_t(64) : size_t(32);
        const size_t bpp = is_r8 ? size_t(1) : size_t(4);
        const size_t tile_stride = align_up(w, SCE_GXM_TILE_SIZEX);
        if ((tile_stride % align_px) == 0) {
            bytes = tile_stride * align_up(h, SCE_GXM_TILE_SIZEY) * bpp;
        } else {
            bytes = align_up(w, align_px) * bpp * h;
        }
    } else if (is_paletted(d.format)) {
        const size_t pal = palette_bytes(d.format);
        if (d.format == Format::P8 && is_pow2(int(w)) && is_pow2(int(h)) && w >= 8 && h >= 8) {
            bytes = pal + w * h;
        } else {
            bytes = pal + align_up(row_pitch(d.format, int(w)), 8) * h;
        }
    } else if (is_block(d.format)) {
        bytes = gxm::chain_bytes(int(w), int(h), gxm::chain_levels(int(w), int(h), d.mips), true, format_bytes(d.format));
    } else if (is_depth(d.format)) {
        const size_t bpp = d.format == Format::D16 ? 2 : 4;
        bytes = align_up(w, SCE_GXM_TILE_SIZEX) * align_up(h, SCE_GXM_TILE_SIZEY) * bpp;
        if (!d.sample_depth) return bytes;
    } else if (is_pow2(int(w)) && is_pow2(int(h)) && w >= 8 && h >= 8)
        bytes = gxm::chain_bytes(int(w), int(h), gxm::chain_levels(int(w), int(h), d.mips), false, format_bytes(d.format));
    else bytes = align_up(w, 8) * format_bytes(d.format) * h;
    bytes = align_up(std::max<size_t>(bytes, 16), 16);
    if (bytes >= kCdramBlock / 2) bytes = align_up(bytes, size_t(256) * 1024);
    return bytes;
}

size_t GxmDevice::texture_memory(const Texture* t) {
    auto* g = static_cast<const GxmTexture*>(t);
    return g ? g->mem.size : 0;
}

bool GxmDevice::texture_bound(const Texture* t) {
    if (!t) return false;
    for (const auto& stage : textures_)
        for (const GxmTexture* slot : stage)
            if (slot == t) return true;
    return false;
}

uint64_t GxmDevice::release_fence(Texture* t) {
    auto* g = static_cast<GxmTexture*>(t);
    if (g) {
        for (auto& stage : textures_)
            for (GxmTexture*& slot : stage)
                if (slot == g) slot = nullptr;
    }
    // ~GxmTexture retires its memory to the scene that last used it.
    return g && g->last_use ? g->last_use : 1;
}

// --- programs --------------------------------------------------------------------------------

std::unique_ptr<Program> GxmDevice::create_program(Stage stage, const void* blob, size_t size, const ProgramLayout* layout) {
    static profile::Counter* const c_scope = profile::counter("gxm: create program");
    profile::Scope scope_(c_scope);
    if (!blob || !patcher_) return nullptr;
    // sceGxmProgramCheck only looks at the magic (on Vita3K at least), and the patcher walks the
    // header's offsets unchecked, so the whole layout is checked first.
    std::string why;
    if (!gxm::validate_gxp(static_cast<const uint8_t*>(blob), size, &why)) {
        RERROR("gxm", "GXP program rejected: %s", why.c_str());
        return nullptr;
    }
    auto p = std::make_unique<GxmProgram>();
    p->stage = stage;
    p->blob.assign(static_cast<const uint8_t*>(blob), static_cast<const uint8_t*>(blob) + size);
    p->gxp = reinterpret_cast<const SceGxmProgram*>(p->blob.data());
    int r = sceGxmProgramCheck(p->gxp);
    if (r < 0) {
        RERROR("gxm", "not a GXP program (0x%08x)", unsigned(r));
        return nullptr;
    }
    bool is_vertex = sceGxmProgramGetType(p->gxp) == SCE_GXM_VERTEX_PROGRAM;
    if (is_vertex != (stage == Stage::Vertex)) {
        RERROR("gxm", "GXP program is a %s program, asked for a %s one", is_vertex ? "vertex" : "fragment",
               stage == Stage::Vertex ? "vertex" : "fragment");
        return nullptr;
    }
    r = sceGxmShaderPatcherRegisterProgram(patcher_, p->gxp, &p->id);
    if (r < 0) {
        RERROR("gxm", "sceGxmShaderPatcherRegisterProgram failed: 0x%08x", unsigned(r));
        p->id = nullptr;
        return nullptr;
    }
    p->serial = next_program_serial_++;
    p->writes_depth = !is_vertex && sceGxmProgramIsDepthReplaceUsed(p->gxp) != SCE_FALSE;
    p->may_discard = !is_vertex && sceGxmProgramIsDiscardUsed(p->gxp) != SCE_FALSE;
    p->default_uniform_bytes = sceGxmProgramGetDefaultUniformBufferSize(p->gxp);
    static_assert(SCE_GXM_MAX_UNIFORM_BUFFERS == gxm::kSecondarySlots);
    unsigned n = sceGxmProgramGetParameterCount(p->gxp);
    // Category 4 carries the byte size, not an element count. Members may
    // precede it, so collect the containers before mapping any uniforms.
    for (unsigned i = 0; i < n; ++i) {
        const auto* param = sceGxmProgramGetParameter(p->gxp, i);
        if (sceGxmProgramParameterGetCategory(param) == SCE_GXM_PARAMETER_CATEGORY_UNIFORM_BUFFER &&
            !gxm::add_secondary_buffer(*p, sceGxmProgramParameterGetResourceIndex(param),
                                       sceGxmProgramParameterGetArraySize(param), sceGxmProgramParameterGetName(param)))
            return nullptr;
    }
    for (unsigned i = 0; i < n; i++) {
        const SceGxmProgramParameter* param = sceGxmProgramGetParameter(p->gxp, i);
        const char* name = sceGxmProgramParameterGetName(param);
        SceGxmParameterCategory cat = sceGxmProgramParameterGetCategory(param);
        if (cat == SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE) {
            GxmProgram::Attribute a;
            a.semantic = semantic_of(sceGxmProgramParameterGetSemantic(param));
            a.index = uint8_t(sceGxmProgramParameterGetSemanticIndex(param));
            if (a.semantic == Semantic::Other) a.semantic = gxm::semantic_from_attribute_name(name, a.index);
            a.reg = sceGxmProgramParameterGetResourceIndex(param);
            a.components = sceGxmProgramParameterGetComponentCount(param) * std::max(1u, sceGxmProgramParameterGetArraySize(param));
            p->attributes.push_back(a);
            ProgramInput in;
            in.semantic = a.semantic;
            in.index = a.index;
            in.register_ = uint8_t(a.reg);
            in.components = uint8_t(std::min(4u, a.components));
            p->inputs.push_back(in);
            if (a.semantic == Semantic::Other) RWARN("gxm", "vertex input %s has no mesh channel", name);
        } else if (cat == SCE_GXM_PARAMETER_CATEGORY_UNIFORM &&
                   sceGxmProgramParameterGetContainerIndex(param) < gxm::kSecondarySlots) {
            // Never feed these offsets to DirectUniform, the cross-stage plan or
            // sceGxmSetUniformDataF on the default buffer (container 14).
            if (!gxm::add_secondary_member(*p, sceGxmProgramParameterGetContainerIndex(param), name,
                                           sceGxmProgramParameterGetResourceIndex(param),
                                           sceGxmProgramParameterGetComponentCount(param),
                                           std::max(1u, sceGxmProgramParameterGetArraySize(param)),
                                           sceGxmProgramParameterGetType(param) == SCE_GXM_PARAMETER_TYPE_F32))
                return nullptr;
        } else if (cat == SCE_GXM_PARAMETER_CATEGORY_UNIFORM && layout) {
            const unsigned components = sceGxmProgramParameterGetComponentCount(param);
            const unsigned raw_array = std::max(1u, sceGxmProgramParameterGetArraySize(param));
            const SceGxmParameterType ptype = sceGxmProgramParameterGetType(param);
            const uint32_t comp_bytes =
                (ptype == SCE_GXM_PARAMETER_TYPE_F16 || ptype == SCE_GXM_PARAMETER_TYPE_U16 ||
                 ptype == SCE_GXM_PARAMETER_TYPE_S16) ? 2u
                : (ptype == SCE_GXM_PARAMETER_TYPE_U8 || ptype == SCE_GXM_PARAMETER_TYPE_S8) ? 1u
                : 4u;
            const gxm::DefaultUniformBounds bounds = gxm::clamp_default_uniform(
                sceGxmProgramParameterGetResourceIndex(param), comp_bytes, components, raw_array,
                p->default_uniform_bytes);
            if (!bounds.in_bounds) continue;
            const unsigned array = bounds.max_array;
            const unsigned clamped_components = array == 1u ? bounds.max_floats : components;
            unsigned floats = bounds.max_floats;
            const ProgramLayout::Constant* c = nullptr;
            for (const auto& k : layout->constants)
                if (k.name == name) c = &k;
            if (!c) {
                if (stage == Stage::Vertex) {
                    p->cross_uniforms.push_back({param, name, clamped_components, array});
                    continue;
                }
                RWARN("gxm", "uniform %s isn't in the program's reflection data: it reads 0", name);
                continue;
            }
            // An array's elements each start a 16-byte register in the constant buffer (HLSL packing), while
            // sceGxmSetUniformDataF takes them packed one after another (it lays them out in the buffer itself): an
            // array of narrower elements is copied one element at a time, leaving the padding out. Four-wide
            // elements are already packed alike.
            const bool by_element = array > 1 && components < 4;
            const unsigned elements = by_element ? std::min(array, unsigned((c->bytes + 15) / 16)) : 1;
            floats = by_element ? components : std::min(floats, unsigned(c->bytes / 4));
            if (c->slot >= 0 && c->slot < kSlots) {
                p->uniform_slot_mask |= (1u << c->slot);
                int direct_f32_dst = -1;
                int direct_f16_dst = -1;
                if (elements == 1 && floats > 0 && floats <= 64 && c->offset >= 0 && c->offset <= 65535 &&
                    floats * 4u <= 65535u && p->default_uniform_bytes > 0) {
                    if (ptype == SCE_GXM_PARAMETER_TYPE_F32) {
                        direct_f32_dst = gxm::probe_direct_f32_uniform(
                            p->default_uniform_bytes, floats, [&](void* dst, unsigned count, const float* src) {
                                return sceGxmSetUniformDataF(dst, param, 0, count, src) >= 0;
                            });
                    } else if (ptype == SCE_GXM_PARAMETER_TYPE_F16) {
                        direct_f16_dst = gxm::probe_direct_f16_uniform(
                            p->default_uniform_bytes, floats, [&](void* dst, unsigned count, const float* src) {
                                return sceGxmSetUniformDataF(dst, param, 0, count, src) >= 0;
                            });
                    }
                }
                if (direct_f32_dst >= 0 && direct_f32_dst <= 65535) {
                    gxm::DirectUniform du;
                    du.dst_off = uint16_t(direct_f32_dst);
                    du.src_off = uint16_t(c->offset);
                    du.bytes = uint16_t(floats * 4u);
                    du.slot = uint8_t(c->slot);
                    p->direct_uniforms.push_back(du);
                    gxm_params_f32_++;
                } else if (direct_f16_dst >= 0 && direct_f16_dst <= 65535) {
                    gxm::DirectF16Uniform hu;
                    hu.dst_off = uint16_t(direct_f16_dst);
                    hu.src_off = uint16_t(c->offset);
                    hu.floats = uint16_t(floats);
                    hu.slot = uint8_t(c->slot);
                    p->direct_f16_uniforms.push_back(hu);
                    gxm_params_f16_++;
                } else {
                    p->fallback_uniforms.push_back({param, c->slot, c->offset, floats, elements});
                    gxm_params_fallback_++;
                }
            }
        } else if (cat == SCE_GXM_PARAMETER_CATEGORY_SAMPLER) {
            GxmProgram::Sampler s{sceGxmProgramParameterGetResourceIndex(param), -1, -1};
            if (layout)
                for (const auto& k : layout->textures)
                    if (k.name == name) {
                        s.slot = k.slot;
                        s.sampler_slot = k.sampler_slot;
                    }
            if (s.slot < 0) {
                if (layout) RWARN("gxm", "sampler %s isn't in the program's reflection data: it reads white", name);
                s.slot = int(s.unit);
            }
            if (s.sampler_slot < 0) s.sampler_slot = s.slot;
            if (s.slot >= 0 && s.slot < kSlots) p->used_tex_mask |= (1u << unsigned(s.slot));
            else p->tex_fast_eligible = false;
            if (s.sampler_slot >= 0 && s.sampler_slot < kSlots) p->used_smp_mask |= (1u << unsigned(s.sampler_slot));
            else p->tex_fast_eligible = false;
            if (s.unit >= kSlots) p->tex_fast_eligible = false;
            p->samplers.push_back(s);
        }
    }
    if (const auto* skin = p->uniform_buffer(0))
        p->skin_palette = is_vertex && skin->bytes >= 48 &&
                          (skin->name == "u_SkinBones" || skin->name == "u_SkinBonesScaled");
    if (const auto* camera = p->uniform_buffer(1); camera && camera->name == "u_PerCamera") {
        p->per_camera = true;
        if (layout) p->camera_copies = gxm::camera_copies(*camera, *layout);
    }
    gxm::coalesce_direct_uniforms(p->direct_uniforms);
    gxm::coalesce_direct_f16_uniforms(p->direct_f16_uniforms);
    if (stage == Stage::Fragment && layout) p->constants = layout->constants;
    p->ub_use_zero_gaps = p->fallback_uniforms.empty() && p->default_uniform_bytes > 0 && p->default_uniform_bytes <= 65535u;
    if (p->ub_use_zero_gaps) {
        p->zero_gaps = gxm::compute_ub_zero_gaps(p->default_uniform_bytes, p->direct_uniforms, p->direct_f16_uniforms);
    }
    // (A cross uniform's place is resolved per paired fragment program in CrossPlan; the vertex
    // program's standalone path clears its gaps and defers direct-uncached checks to CrossPlan.)
    p->ub_direct_uncached_ok = p->ub_use_zero_gaps && p->zero_gaps.empty() && p->direct_f16_uniforms.empty() &&
                               p->cross_uniforms.empty() && gxm::direct_uniforms_uncached_ok(p->direct_uniforms);
    for (uint32_t m = p->uniform_slot_mask; m != 0; m &= (m - 1u)) {
        p->used_slots[p->used_slot_count++] = uint8_t(__builtin_ctz(m));
    }
    p->ub_pack_cache_eligible = stage == Stage::Fragment && !p->ub_direct_uncached_ok &&
                                p->default_uniform_bytes > 0 && p->default_uniform_bytes <= 1024u &&
                                p->used_slot_count > 0 && p->used_slot_count <= gxm::BoundUbState::kMaxTrackedSlots;
    p->tex_layout_sig = p->tex_fast_eligible ? gxm::pack_tex_layout_sig(p->samplers.data(), p->samplers.size()) : 0u;
    return p;
}

void GxmDevice::attach_rigid_vertex_program(Program* skinned_vs, std::unique_ptr<Program> rigid_vs) {
    if (!skinned_vs || !rigid_vs) return;
    auto* sv = static_cast<GxmProgram*>(skinned_vs);
    auto* rv = static_cast<GxmProgram*>(rigid_vs.get());
    if (sv->stage != Stage::Vertex || rv->stage != Stage::Vertex || !sv->skin_palette || rv->skin_palette) return;
    sv->rigid_vs = std::move(rigid_vs);
}

SceGxmVertexProgram* GxmDevice::vertex_program(GxmProgram* vs, const DrawCall& c, bool index32, bool identity_skin,
                                               uint8_t (&fallback_stream_of)[17], const uint8_t*& out_stream_of,
                                               uint8_t& out_stream_count,
                                               const GxmProgram::VpCache::Entry** out_entry) {
    if (vs->vp_cache) {
        if (const auto* e = vs->vp_cache->find(c, index32, identity_skin)) {
            out_stream_of = e->stream_of;
            out_stream_count = e->gxm_stream_count;
            if (out_entry) *out_entry = e;
            return e->vp;
        }
    }
    // The layout: each GXP attribute from the call's attribute of the same semantic, or the
    // defaults stream (stride 0) for a channel the mesh doesn't have. Assign GXM stream indices
    // canonically (ascending real mesh stream index, default_attribs_ stream 16 last) so real
    // mesh streams stay at stable hardware stream slots across vertex-shader switches.
    VertexProgramKey key;
    key.vs_serial = vs->serial;
    unsigned na = 0, ns = 0;
    uint8_t attr_call_stream[16]{};
    uint32_t real_stream_mask = 0;
    bool uses_default_stream = false;
    const unsigned index_source = index32 ? SCE_GXM_INDEX_SOURCE_INDEX_32BIT : SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    for (const GxmProgram::Attribute& in : vs->attributes) {
        if (na >= 16) break;
        const VertexAttrib* a = nullptr;
        for (int i = 0; i < c.attrib_count; i++)
            if (c.attribs[i].semantic == in.semantic && (in.semantic != Semantic::TexCoord || c.attribs[i].index == in.index)) {
                a = &c.attribs[i];
                break;
            }
        // A CPU-deformed mesh can still carry its original blend channels.
        if (identity_skin && (in.semantic == Semantic::BlendWeight || in.semantic == Semantic::BlendIndices)) a = nullptr;
        SceGxmVertexAttribute& ga = key.attrs[na];
        ga.regIndex = uint16_t(in.reg);
        bool ok = false;
        if (a && a->stream < c.stream_count) {
            ga.format = attribute_format(a->format, ok);
            ga.componentCount = a->dim;
            ga.offset = a->offset;
        }
        const int call_stream = ok ? a->stream : 16;
        if (!ok) {
            ga.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            ga.componentCount = 4;
            ga.offset = vs->skin_palette && in.semantic == Semantic::BlendWeight
                            ? 64 : uint16_t(default_vertex_attrib_offset(*vs, in.semantic, in.index));
            uses_default_stream = true;
        } else {
            real_stream_mask |= (1u << unsigned(call_stream));
        }
        attr_call_stream[na++] = uint8_t(call_stream);
    }
    int call_to_gxm[17];
    std::fill(std::begin(call_to_gxm), std::end(call_to_gxm), -1);
    for (uint32_t m = real_stream_mask; m; m &= m - 1u) {
        const int cs = __builtin_ctz(m);
        call_to_gxm[cs] = int(ns);
        fallback_stream_of[ns] = uint8_t(cs);
        key.streams[ns].stride = uint16_t(c.streams[cs].stride);
        key.streams[ns].indexSource = c.streams[cs].instanced ? uint16_t(SCE_GXM_INDEX_SOURCE_INSTANCE_16BIT)
                                                              : uint16_t(index_source);
        ns++;
    }
    if (uses_default_stream) {
        call_to_gxm[16] = int(ns);
        fallback_stream_of[ns] = 16u;
        key.streams[ns].stride = 0;
        key.streams[ns].indexSource = uint16_t(index_source);
        ns++;
    }
    for (unsigned i = 0; i < na; ++i) {
        key.attrs[i].streamIndex = uint16_t(call_to_gxm[attr_call_stream[i]]);
    }
    key.na = uint8_t(na);
    key.ns = uint8_t(ns);
    SceGxmVertexProgram* vp = nullptr;
    auto it = vertex_programs_.find(key);
    if (it != vertex_programs_.end()) {
        vp = it->second;
    } else {
        static profile::Counter* const c_vp = profile::counter("gxm: patcher vertex program");
        profile::Scope sc_vp(c_vp);
        int r = sceGxmShaderPatcherCreateVertexProgram(patcher_, vs->id, key.attrs, na, key.streams, ns, &vp);
        if (r < 0) {
            RERROR("gxm", "sceGxmShaderPatcherCreateVertexProgram failed: 0x%08x", unsigned(r));
            vp = nullptr;
        }
        vertex_programs_.emplace(key, vp);
    }
    const GxmProgram::VpCache::Entry* remembered = nullptr;
    if (GxmProgram::VpCache::cacheable(c)) {
        if (!vs->vp_cache) vs->vp_cache = std::make_unique<GxmProgram::VpCache>();
        remembered = vs->vp_cache->remember(c, index32, identity_skin, vp, fallback_stream_of, uint8_t(ns));
    }
    out_stream_of = remembered ? remembered->stream_of : fallback_stream_of;
    out_stream_count = uint8_t(ns);
    if (out_entry) *out_entry = remembered;
    return vp;
}

Program* GxmDevice::sprite_grid_program(Program* vs, Program* base, const ProgramLayout& layout, const BlendState& blend) {
    if (!vs || !base || lost_) return nullptr;
    auto& cache = static_cast<GxmProgram*>(base)->fp_cache;
    if (!cache) return nullptr;
    if (!cache->tried_grid) {
        cache->tried_grid = true;
        std::vector<uint8_t> blob;
        if (!gxm::load_precompiled(gxm::sprite_grid_job(), blob)) return nullptr;
        auto extended = layout;
        extended.constants.push_back({"_GridST", 7, 0, 16});
        extended.textures.push_back({"_Grid", 15, 15});
        cache->sprite_grid = create_program(Stage::Fragment, blob.data(), blob.size(), &extended);
        if (cache->sprite_grid) cache->sprite_grid->debug_name = "sprite-grid";
    }
    auto* ps = static_cast<GxmProgram*>(cache->sprite_grid.get());
    if (!ps || !fragment_program(ps, static_cast<GxmProgram*>(vs), blend)) return nullptr;
    RLOG_ONCE("gxm", "patched sprite light grid");
    return ps;
}

Program* GxmDevice::sprite_grid_base_program(Program* vs, Program* base, const ProgramLayout& layout,
                                             const BlendState& blend) {
    if (!vs || !base || lost_) return nullptr;
    auto& cache = static_cast<GxmProgram*>(base)->fp_cache;
    if (!cache) {
        cache = std::make_unique<GxmProgram::FpCache>();
        cache->epoch = fp_cache_epoch_;
    }
    if (!cache->tried_grid_base) {
        cache->tried_grid_base = true;
        std::vector<uint8_t> blob;
        if (!gxm::load_precompiled(gxm::sprite_grid_base_job(), blob)) return nullptr;
        auto extended = layout;
        extended.constants.push_back({"_GridST", 7, 0, 16});
        extended.textures.push_back({"_Grid", 15, 15});
        cache->sprite_grid_base = create_program(Stage::Fragment, blob.data(), blob.size(), &extended);
        if (cache->sprite_grid_base) cache->sprite_grid_base->debug_name = "sprite-grid-base";
    }
    auto* ps = static_cast<GxmProgram*>(cache->sprite_grid_base.get());
    if (!ps || !fragment_program(ps, static_cast<GxmProgram*>(vs), blend)) return nullptr;
    RLOG_ONCE("gxm", "patched fused sprite light grid");
    return ps;
}

std::unique_ptr<Texture> GxmDevice::sprite_grid_texture(int w, int h, const uint8_t* pixels) {
    return sprite_grid_texture_versioned(w, h, pixels, 0);
}

std::unique_ptr<Texture> GxmDevice::sprite_grid_texture_versioned(int w, int h, const uint8_t* pixels,
                                                                  uint64_t version) {
    if (!in_scene_ || lost_ || !pixels || w < 2 || h < 2 || w > 64 || h > 36 || !transient_mem_) return {};
    if (version != 0) {
        for (const CachedGridTex& ce : grid_tex_cache_) {
            if (ce.version == version && ce.scene == scene_number_ && ce.wrap_epoch == transient_wrap_epoch_ &&
                ce.w == w && ce.h == h && ce.ptr) {
                auto t = grid_tex_pool_.create();
                t->tex = ce.tex;
                t->desc.width = w;
                t->desc.height = h;
                t->stride = ce.stride;
                t->mem.ptr = ce.ptr;
                t->mem.size = ce.size;
                return t;
            }
        }
    }
    // The scene fence on the transient ring owns this span. Never wait for a previous frame.
    const size_t stride = align_up(size_t(w), 8) * 4, size = stride * h;
    const size_t lo = transient_head_ + size > transient_mem_.size ? 0 : transient_head_;
    if (lo == 0 && transient_head_ > transient_frame_start_ && transient_frame_start_ < size) return {};
    for (const auto& entry : transient_frames_)
        if (entry.first.first < lo + size && entry.first.second > lo && !fence_done(entry.second)) return {};
    auto* data = transient(size);
    if (!data || !in_scene_) return {};
    if (stride == size_t(w) * 4) {
        std::memcpy(data, pixels, size);
    } else {
        for (int j = 0; j < h; ++j) std::memcpy(data + j * stride, pixels + j * w * 4, w * 4);
    }
    auto t = grid_tex_pool_.create();
    if (sceGxmTextureInitLinear(&t->tex, data, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, w, h, 0) < 0) return {};
    t->desc.width = w;
    t->desc.height = h;
    t->stride = stride;
    t->mem.ptr = data;
    t->mem.size = size;
    if (version != 0) {
        CachedGridTex& ce = grid_tex_cache_[grid_tex_cache_next_++ & 7u];
        ce.version = version;
        ce.scene = scene_number_;
        ce.wrap_epoch = transient_wrap_epoch_;
        ce.w = w;
        ce.h = h;
        ce.stride = stride;
        ce.size = size;
        ce.ptr = data;
        ce.tex = t->tex;
    }
    return t;
}

Program* GxmDevice::sprite_alpha_program(Program* vs, Program* base, const ProgramLayout& layout,
                                         const BlendState& blend) {
    // The base pass has already drawn. Keep its exact sampler and cross-uniform layout.
    if (!vs || !base || lost_) return nullptr;
    auto& cache = static_cast<GxmProgram*>(base)->fp_cache;
    if (!cache) return nullptr;
    if (!cache->tried_alpha) {
        cache->tried_alpha = true;
        std::vector<uint8_t> blob;
        if (!gxm::load_precompiled(gxm::sprite_alpha_job(), blob)) return nullptr;
        cache->sprite_alpha = create_program(Stage::Fragment, blob.data(), blob.size(), &layout);
        if (cache->sprite_alpha) cache->sprite_alpha->debug_name = base->debug_name;
    }
    // Probe this VS and write mask before accepting the split. A failed patch must not drop alpha.
    auto* ps = static_cast<GxmProgram*>(cache->sprite_alpha.get());
    if (!ps || !fragment_program(ps, static_cast<GxmProgram*>(vs), blend)) return nullptr;
    if (!cache->logged_alpha) {
        cache->logged_alpha = true;
        RLOG("gxm", "patched sprite alpha replay for %s", base->debug_name.c_str());
    }
    return ps;
}

SceGxmFragmentProgram* GxmDevice::fragment_program(GxmProgram* ps, const GxmProgram* vs, const BlendState& b) {
    const uint64_t blend_key = gxm::pack_blend_key(b);
    if (ps->last_fp_epoch == fp_cache_epoch_) {
        if (ps->last_fp[0].valid && ps->last_fp[0].vs_serial == vs->serial && ps->last_fp[0].blend_key == blend_key)
            return ps->last_fp[0].fp;
        if (ps->last_fp[1].valid && ps->last_fp[1].vs_serial == vs->serial && ps->last_fp[1].blend_key == blend_key) {
            std::swap(ps->last_fp[0], ps->last_fp[1]);
            return ps->last_fp[0].fp;
        }
    }
    if (ps->fp_cache) {
        auto& fc = *ps->fp_cache;
        if (fc.epoch == fp_cache_epoch_) {
            for (int idx = 0; idx < GxmProgram::FpCache::kCap; ++idx) {
                const auto& e = fc.entries[idx];
                if (e.valid && e.vs_serial == vs->serial && e.blend_key == blend_key) {
                    fc.last = uint8_t(idx);
                    if (ps->last_fp_epoch == fp_cache_epoch_) ps->last_fp[1] = ps->last_fp[0];
                    else ps->last_fp[1].valid = false;
                    ps->last_fp[0] = e;
                    ps->last_fp_epoch = fp_cache_epoch_;
                    return e.fp;
                }
            }
        } else {
            for (auto& e : fc.entries) e.valid = false;
            fc.last = fc.next = 0;
            fc.epoch = fp_cache_epoch_;
        }
    }
    const uint8_t color_mask =
        uint8_t(((b.write_mask & 8) ? SCE_GXM_COLOR_MASK_R : 0) | ((b.write_mask & 4) ? SCE_GXM_COLOR_MASK_G : 0) |
                ((b.write_mask & 2) ? SCE_GXM_COLOR_MASK_B : 0) | ((b.write_mask & 1) ? SCE_GXM_COLOR_MASK_A : 0));
    const bool blend = b.enabled();
    FragmentProgramKey key;
    key.ps_serial = ps->serial;
    key.vs_serial = vs->serial;
    key.color_mask = color_mask;
    key.color_func = uint8_t(blend ? blend_func(b.op) : SCE_GXM_BLEND_FUNC_NONE);
    key.alpha_func = uint8_t(blend ? blend_func(b.op_alpha) : SCE_GXM_BLEND_FUNC_NONE);
    key.color_src = uint8_t(blend_factor(b.src));
    key.color_dst = uint8_t(blend_factor(b.dst));
    key.alpha_src = uint8_t(blend_factor(b.src_alpha));
    key.alpha_dst = uint8_t(blend_factor(b.dst_alpha));
    SceGxmFragmentProgram* fp = nullptr;
    auto it = fragment_programs_.find(key);
    if (it != fragment_programs_.end()) {
        fp = it->second;
    } else {
        SceGxmBlendInfo bi{};
        bi.colorMask = key.color_mask;
        bi.colorFunc = key.color_func;
        bi.alphaFunc = key.alpha_func;
        bi.colorSrc = key.color_src;
        bi.colorDst = key.color_dst;
        bi.alphaSrc = key.alpha_src;
        bi.alphaDst = key.alpha_dst;
        const bool plain = !blend && bi.colorMask == SCE_GXM_COLOR_MASK_ALL;
        static profile::Counter* const c_fp = profile::counter("gxm: patcher fragment program");
        profile::Scope sc_fp(c_fp);
        int r = sceGxmShaderPatcherCreateFragmentProgram(patcher_, ps->id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                         SCE_GXM_MULTISAMPLE_NONE, plain ? nullptr : &bi, vs->gxp, &fp);
        if (r < 0) {
            RERROR("gxm", "sceGxmShaderPatcherCreateFragmentProgram failed: 0x%08x", unsigned(r));
            fp = nullptr;
        }
        fragment_programs_.emplace(key, fp);
    }
    if (!ps->fp_cache) {
        ps->fp_cache = std::make_unique<GxmProgram::FpCache>();
        ps->fp_cache->epoch = fp_cache_epoch_;
    }
    auto& fc = *ps->fp_cache;
    uint8_t slot = fc.next;
    if (slot == fc.last && fc.entries[slot].valid) slot = uint8_t((slot + 1) & (GxmProgram::FpCache::kCap - 1));
    fc.next = uint8_t((slot + 1) & (GxmProgram::FpCache::kCap - 1));
    fc.last = slot;
    auto& e = fc.entries[slot];
    e.valid = true;
    e.vs_serial = vs->serial;
    e.blend_key = blend_key;
    e.fp = fp;
    if (ps->last_fp_epoch == fp_cache_epoch_) ps->last_fp[1] = ps->last_fp[0];
    else ps->last_fp[1].valid = false;
    ps->last_fp[0] = e;
    ps->last_fp_epoch = fp_cache_epoch_;
    return fp;
}

// --- state and scenes ----------------------------------------------------------------------

void GxmDevice::bind(GxmTexture* color, GxmTexture* depth) {
    color_ = color && color->is_color_target ? color : nullptr;
    depth_ = depth && depth->is_depth_target ? depth : nullptr;
    if (in_scene_ && (scene_color_ != color_ || scene_depth_ != depth_)) end_scene();
    if (color_) {
        target_w_ = color_->desc.width;
        target_h_ = color_->desc.height;
    } else if (depth_) {
        target_w_ = depth_->desc.width;
        target_h_ = depth_->desc.height;
    } else {
        target_w_ = kDisplayWidth;
        target_h_ = kDisplayHeight;
    }
}

void GxmDevice::set_render_target(Texture* color, Texture* depth) {
    bind(static_cast<GxmTexture*>(color), static_cast<GxmTexture*>(depth));
    viewport_ = {0, 0, target_w_, target_h_};
    if (in_scene_) viewport_clip_dirty_ = true;
}

void GxmDevice::forget(GxmTexture* t) {
    if (scene_color_ == t || scene_depth_ == t) end_scene();
    if (color_ == t || depth_ == t) bind(color_ == t ? nullptr : color_, depth_ == t ? nullptr : depth_);
    for (int s = 0; s < 2; s++) {
        bool cleared = false;
        for (int u = 0; u < kSlots; u++) {
            if (textures_[s][u] == t) {
                textures_[s][u] = nullptr;
                cleared = true;
            }
            if (state_cache_.tex[s][u] == t) {
                state_cache_.tex[s][u] = nullptr;
                cleared = true;
            }
        }
        if (cleared) state_cache_.draw.invalidate_textures_stage(s);
    }
}

void GxmDevice::target_size(int& width, int& height) const {
    width = target_w_;
    height = target_h_;
}

void GxmDevice::begin_scene(bool readback_sync) {
    if (in_scene_ || lost_) return;
    SceGxmRenderTarget* rt;
    const SceGxmColorSurface* cs;
    const SceGxmDepthStencilSurface* ds;
    SceGxmSyncObject* sync = nullptr;
    if (color_) {
        rt = render_target(color_->desc.width, color_->desc.height);
        cs = &color_->color;
        ds = depth_ ? &depth_->depth : nullptr;
    } else if (depth_) {
        // Depth only: GXM needs a colour surface; a disabled one.
        static SceGxmColorSurface disabled;
        static bool made = false;
        if (!made) {
            sceGxmColorSurfaceInitDisabled(&disabled);
            made = true;
        }
        rt = render_target(depth_->desc.width, depth_->desc.height);
        cs = &disabled;
        ds = &depth_->depth;
    } else {
        rt = render_target(kDisplayWidth, kDisplayHeight);
        cs = &display_surface_[back_];
        ds = &display_depth_tex_.depth;
        // A read-back's empty scene on the presented buffer leaves it as it is and must not wait
        // on the display queue, which holds that buffer until a later flip.
        sync = readback_sync ? nullptr : display_sync_[back_];
    }
    if (!rt) return;
    // A kept surface stores its depth and stencil at the scene's end, and loads them at the start while either may
    // hold anything but the background. Surfaces that never stored keep GXM's defaults with zero setter calls; if
    // a speculative stencil probe demotes back to non-storing, both modes are explicitly reset to DISABLED.
    SceGxmDepthStencilSurface* keep_surface = nullptr;
    bool has_stencil = false;
    bool* hw_store = nullptr;
    bool* hw_load = nullptr;
    SurfaceKeep* keep = bound_keep(&keep_surface, &has_stencil, &hw_store, &hw_load);
    const gxm::SceneKeepModes km = gxm::begin_scene_modes(keep);
    const bool stores = km.stores;
    const bool loads = km.loads;
    if (keep_surface && hw_store && hw_load) {
        if (stores != *hw_store) {
            sceGxmDepthStencilSurfaceSetForceStoreMode(
                keep_surface,
                stores ? SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED : SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
            *hw_store = stores;
        }
        if (loads != *hw_load) {
            sceGxmDepthStencilSurfaceSetForceLoadMode(
                keep_surface,
                loads ? SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED : SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
            *hw_load = loads;
        }
    }
    const bool sync_prof = !readback_sync && gpu_sync_window_active();
    if (sync_prof && ended_scenes_ > 1 && !fence_done(ended_scenes_)) {
        sceGxmFinish(ctx_);
        const double tw0 = platform::now();
        while (!fence_done(ended_scenes_) && platform::now() - tw0 < 5.0) sceKernelDelayThread(50);
    }
    const double t_begin = (gpu_profile_enabled_ && !readback_sync) ? platform::now() : 0.0;
    int r = sceGxmBeginScene(ctx_, 0, rt, nullptr, nullptr, sync, cs, ds);
    if (gpu_profile_enabled_ && !readback_sync) {
        const double d = platform::now() - t_begin;
        gxm_t_scene_ += d;
        if (gxm_profile_window()) {
            gxm_t_begin_win_ += d;
            gxm_scenes_win_++;
        }
    }
    if (r < 0) {
        RERROR("gxm", "sceGxmBeginScene failed: 0x%08x", unsigned(r));
        return;
    }
    if (!readback_sync) {
        counters().rt_switches++;
        if (gpu_profile_enabled_) gxm_profile_scenes_++;
    }
    in_scene_ = true;
    scene_color_ = color_;
    scene_depth_ = depth_;
    scene_keep_ = keep;
    scene_stencil_ = has_stencil;
    scene_stores_ = stores;
    scene_loads_ = loads;
    if (!readback_sync) gxm::on_begin_scene(keep, km);
    if (sync_prof) {
        scene_prof_active_ = true;
        scene_prof_t0_ = t_begin;
        scene_prof_stage_ = gpu_stage_depth_ > 0 ? gpu_open_stage_ : GpuStage::Frame;
        char tbuf[64];
        if (color_) {
            std::snprintf(tbuf, sizeof tbuf, "RT %dx%d %s%s", color_->desc.width, color_->desc.height,
                          color_->desc.format == Format::R8 ? "R8" : "RGBA8", depth_ ? "+DS" : "");
        } else if (depth_) {
            std::snprintf(tbuf, sizeof tbuf, "DepthOnly %dx%d", depth_->desc.width, depth_->desc.height);
        } else {
            std::snprintf(tbuf, sizeof tbuf, "backbuffer %dx%d+DS", kDisplayWidth, kDisplayHeight);
        }
        scene_prof_target_ = tbuf;
        scene_prof_passes_.clear();
        if (!gpu_pass_label_.empty()) scene_prof_passes_.push_back(gpu_pass_label_);
        scene_prof_loads_ds_ = loads;
        scene_prof_stores_ds_ = stores;
        scene_prof_draws_ = 0;
        scene_prof_tris_ = 0;
        scene_prof_clears_ = 0;
        scene_prof_stencil_draws_ = 0;
        scene_prof_dump_.clear();
    }
    if (stores) kept_scenes_++;
    if (loads) loaded_scenes_++;
    opaque_.reset();
    if (track_alpha_ && scene_color_ && scene_color_->clear_known &&
        is_unorm8_rgba_target(scene_color_->desc.format) && scene_color_->clear_rgba[3] == 1.0f) {
        opaque_.clear({0, 0, scene_color_->desc.width, scene_color_->desc.height}, scene_color_->desc.width,
                      scene_color_->desc.height, 0.0f, 1.0f);
    }
    scene_draws_ = scene_clears_ = 0;
    if (!color_ && !depth_ && !readback_sync) back_drawn_ = true;
    if (scene_color_) scene_color_->last_use = scene_color_->last_write = scene_number_;
    if (scene_depth_) scene_depth_->last_use = scene_depth_->last_write = scene_number_;
    reset_scene_state_cache();
    apply_viewport();
}

bool GxmDevice::end_scene() {
    if (!in_scene_) return !lost_;
    // A storing scene stores the chip's depth and stencil together, and a later scene loads both while either is live:
    // a pending clear of one is drawn here when the other is live, so that load doesn't bring back what it cleared.
    if (gxm::pending_clear_at_end(scene_keep_, scene_stores_)) draw_pending_clear();
    // A pending colour clear is drawn: the scene stores its colour.
    if (color_pending_) draw_pending_color();
    SceGxmNotification n;
    n.address = fence_word_;
    n.value = uint32_t(scene_number_);
    const bool sync_prof = scene_prof_active_;
    scene_prof_active_ = false;
    const double t_end = gpu_profile_enabled_ ? platform::now() : 0.0;
    int r = sceGxmEndScene(ctx_, nullptr, &n);
    const double t_after_end = gpu_profile_enabled_ ? platform::now() : 0.0;
    if (gpu_profile_enabled_) {
        gxm_t_scene_ += t_after_end - t_end;
        if (gxm_profile_window()) {
            const double us = (t_after_end - t_end) * 1e6;
            gxm_t_end_win_ += t_after_end - t_end;
            gxm_end_hist_[us < 50 ? 0 : us < 100 ? 1 : us < 200 ? 2 : us < 500 ? 3 : 4]++;
        }
    }
    in_scene_ = false;
    scene_color_ = nullptr;
    scene_depth_ = nullptr;
    if (scene_clears_ && !scene_draws_) clear_only_scenes_++;
    // A background clear still pending is dropped: nothing in the scene used what it clears, and the next scene starts
    // from the background.
    gxm::end_scene_pending(scene_keep_);
    // A scene that didn't store leaves nothing for the next one to load: what it held that differed from the
    // background is lost, and the next scene starts from the background.
    const bool had_stencil_live = scene_keep_ && scene_keep_->stencil_live;
    if (gxm::end_scene_keep(scene_keep_, scene_stores_)) {
        dropped_scenes_++;
        if (had_stencil_live) ++stencil_discard_epoch_;
    }
    scene_keep_ = nullptr;
    scene_stencil_ = false;
    scene_stores_ = false;
    scene_loads_ = false;
    if (r < 0) {
        // Its notification may never come: its fence stays pending for good (ended_scenes_
        // doesn't reach it), so nothing its draws read is reused, and the device stops.
        RERROR("gxm", "sceGxmEndScene of scene %llu failed: 0x%08x", (unsigned long long)scene_number_, unsigned(r));
        scene_number_++;
        lose("a scene could not be ended");
        return false;
    }
    ended_scenes_ = scene_number_;
    scene_number_++;
    scenes_++;
    if (sync_prof) {
        sceGxmFinish(ctx_);
        const double tw0 = platform::now();
        while (!fence_done(ended_scenes_) && platform::now() - tw0 < 5.0) sceKernelDelayThread(50);
        const double t_done = platform::now();
        const double sub_ms = (t_after_end - scene_prof_t0_) * 1000.0;
        const double gpu_ms = (t_done - t_after_end) * 1000.0;
        const double tot_ms = (t_done - scene_prof_t0_) * 1000.0;
        const int sidx = int(scene_prof_stage_);
        if (sidx >= 0 && sidx < int(GpuStage::Count)) gpu_stage_ms_[sidx] += float(gpu_ms);
        gpu_frame_gpu_sum_ms_ += float(gpu_ms);
        std::string passes;
        for (size_t i = 0; i < scene_prof_passes_.size(); i++) {
            if (i) passes += "+";
            passes += scene_prof_passes_[i];
        }
        if (passes.empty()) passes = "(unlabeled)";
        char keybuf[256];
        std::snprintf(keybuf, sizeof keybuf, "%s | %s | ds=%c%c", scene_prof_target_.c_str(), passes.c_str(),
                      scene_prof_loads_ds_ ? 'L' : '-', scene_prof_stores_ds_ ? 'S' : '-');
        SceneBucket& b = gxm_scene_buckets_[keybuf];
        b.count++;
        b.gpu_ms_sum += gpu_ms;
        if (gpu_ms > b.gpu_ms_max) b.gpu_ms_max = gpu_ms;
        b.sub_ms_sum += sub_ms;
        b.tot_ms_sum += tot_ms;
        b.draws_sum += scene_prof_draws_;
        b.tris_sum += scene_prof_tris_;
        b.clears_sum += scene_prof_clears_;
        b.stencil_draws_sum += scene_prof_stencil_draws_;
        if (gpu_dump_frame_ >= 0 && (gpu_frame_num_ == gpu_dump_frame_ || gpu_frame_num_ == gpu_dump_frame_ + 1)) {
            RLOG("gxm-dump",
                 "f%d scene#%llu [%s] draws=%u tris=%u clears=%u stencil=%u | sub=%.3f ms gpu=%.3f ms tot=%.3f ms",
                 gpu_frame_num_, (unsigned long long)ended_scenes_, keybuf, scene_prof_draws_, scene_prof_tris_,
                 scene_prof_clears_, scene_prof_stencil_draws_, sub_ms, gpu_ms, tot_ms);
            for (const std::string& line : scene_prof_dump_) RLOG("gxm-dump", "  %s", line.c_str());
        }
    }
    return true;
}

bool GxmDevice::finish() {
    if (!end_scene()) return false;
    double t0 = platform::now();
    sceGxmFinish(ctx_);
    // The last scene's notification too: Vita3K's sceGxmFinish returns before its renderer
    // thread has drawn (its notifications are written when it has). On a console both agree.
    // The fence is never assumed: on a timeout it stays pending and the device is lost.
    while (!fence_done(ended_scenes_) && platform::now() - t0 < 5.0) sceKernelDelayThread(100);
    add_gpu_wait(platform::now() - t0);
    if (!fence_done(ended_scenes_)) {
        RERROR("gxm", "scene %llu not finished after 5 s", (unsigned long long)ended_scenes_);
        lose("the GPU did not finish");
        return false;
    }
    return true;
}

void GxmDevice::apply_viewport() {
    if (!in_scene_) return;
    viewport_clip_dirty_ = false;
    const Viewport& v = viewport_;
    int x0 = std::max(0, v.x), y0 = std::max(0, v.y);
    auto clip_end = [](int origin, int extent, int limit) {
        return int(std::clamp<int64_t>(int64_t(origin) + extent, 0, limit));
    };
    int x1 = clip_end(v.x, v.width, target_w_), y1 = clip_end(v.y, v.height, target_h_);
    if (scissor_on_) {
        x0 = std::max(x0, scissor_.x);
        y0 = std::max(y0, scissor_.y);
        x1 = clip_end(scissor_.x, scissor_.width, x1);
        y1 = clip_end(scissor_.y, scissor_.height, y1);
    }
    const bool clip_all = (x1 <= x0 || y1 <= y0);
    const unsigned cx0 = clip_all ? 0u : unsigned(x0);
    const unsigned cy0 = clip_all ? 0u : unsigned(y0);
    const unsigned cx1 = clip_all ? 0u : unsigned(x1 - 1);
    const unsigned cy1 = clip_all ? 0u : unsigned(y1 - 1);
    if (!state_cache_.vp_rect_set || state_cache_.vp_rect.x != v.x || state_cache_.vp_rect.y != v.y ||
        state_cache_.vp_rect.width != v.width || state_cache_.vp_rect.height != v.height) {
        const float hw = float(v.width) * 0.5f, hh = float(v.height) * 0.5f;
        // D3D's mapping: clip x -1 at the left edge, clip y +1 at the top row, z as it is.
        sceGxmSetViewport(ctx_, float(v.x) + hw, hw, float(v.y) + hh, -hh, 0.0f, 1.0f);
        state_cache_.vp_rect = v;
        state_cache_.vp_rect_set = true;
    }
    if (!state_cache_.clip_set || state_cache_.clip_all != clip_all || state_cache_.clip_x0 != cx0 ||
        state_cache_.clip_y0 != cy0 || state_cache_.clip_x1 != cx1 || state_cache_.clip_y1 != cy1) {
        if (clip_all) sceGxmSetRegionClip(ctx_, SCE_GXM_REGION_CLIP_ALL, 0, 0, 0, 0);
        else sceGxmSetRegionClip(ctx_, SCE_GXM_REGION_CLIP_OUTSIDE, cx0, cy0, cx1, cy1);
        state_cache_.clip_all = clip_all;
        state_cache_.clip_x0 = cx0;
        state_cache_.clip_y0 = cy0;
        state_cache_.clip_x1 = cx1;
        state_cache_.clip_y1 = cy1;
        state_cache_.clip_set = true;
    }
}

void GxmDevice::set_viewport(const Viewport& v) {
    if (viewport_.x == v.x && viewport_.y == v.y && viewport_.width == v.width && viewport_.height == v.height) return;
    viewport_ = v;
    if (in_scene_) viewport_clip_dirty_ = true;
}

void GxmDevice::set_scissor(const Viewport& v) {
    if (scissor_.x == v.x && scissor_.y == v.y && scissor_.width == v.width && scissor_.height == v.height) return;
    scissor_ = v;
    if (in_scene_ && scissor_on_) viewport_clip_dirty_ = true;
}

SurfaceKeep* GxmDevice::bound_keep(SceGxmDepthStencilSurface** surface, bool* stencil, bool** hw_store, bool** hw_load) {
    // The back buffer's depth is S8D24; a colour target without a depth target has no depth surface.
    GxmTexture* dtex = depth_ ? depth_ : (!color_ ? &display_depth_tex_ : nullptr);
    if (surface) *surface = dtex ? &dtex->depth : nullptr;
    if (stencil) *stencil = dtex ? dtex->has_stencil : false;
    if (hw_store) *hw_store = dtex ? &dtex->ds_force_store : nullptr;
    if (hw_load) *hw_load = dtex ? &dtex->ds_force_load : nullptr;
    return dtex ? &dtex->keep : nullptr;
}

// GXM reads a surface's store mode at sceGxmBeginScene, so a scene already running at the surface's first stencil
// use can't store. If its depth is still the background, it ends here and the draw begins a scene that stores; its
// stencil is 0 (nothing has written it), so nothing is lost. If it holds depth, it keeps running, so its later draws
// test that depth and the new stencil on chip, as on D3D11. Only a split before the surface's next clear drops them
// then, once per surface; check_lost counts and logs the draws that test them.
void GxmDevice::discard_depth_stencil(Texture* depth) {
    auto* g = static_cast<GxmTexture*>(depth);
    GxmTexture* target = (g && g->is_depth_target) ? g : (!g ? &display_depth_tex_ : nullptr);
    if (!target) return;
    // End any open scene targeting this depth surface before clearing live tracking, so a subsequent
    // reuse + clear(depth=0) opens a fresh scene with hardware background 0 rather than skipping the
    // clear while stale depth values are still physically live on chip.
    const bool active_on_surface =
        in_scene_ && (scene_depth_ == target || (target == &display_depth_tex_ && !scene_color_ && !scene_depth_));
    if (gxm::discard_needs_end_scene(active_on_surface)) end_scene();
    gxm::reset_discarded_keep(&target->keep);
}

void GxmDevice::retain_depth(Texture* depth) {
    auto* g = static_cast<GxmTexture*>(depth);
    GxmTexture* target = (g && g->is_depth_target) ? g : (!g ? &display_depth_tex_ : nullptr);
    if (!target) return;
    const bool active_on_surface =
        in_scene_ && (scene_depth_ == target || (target == &display_depth_tex_ && !scene_color_ && !scene_depth_));
    if (gxm::retain_depth_keep(&target->keep, active_on_surface, scene_stores_)) end_scene();
}

Texture* GxmDevice::snapshot_depth(Texture* depth) {
    auto* g = static_cast<GxmTexture*>(depth);
    if (!g || !g->is_depth_target || !g->sampleable_depth || lost_) return nullptr;
    const bool active_on_surface =
        in_scene_ && (scene_depth_ == g || (g == &display_depth_tex_ && !scene_color_ && !scene_depth_));
    if (active_on_surface) end_scene();
    return g;
}

void GxmDevice::keep_stencil() {
    bool has_stencil = false;
    SurfaceKeep* k = bound_keep(nullptr, &has_stencil);
    if (gxm::keep_on_stencil_use(k, has_stencil, in_scene_)) end_scene();
}

void GxmDevice::check_lost(bool tests_depth, bool tests_stencil) {
    const gxm::LostCheck lc = gxm::check_lost_keep(scene_keep_, tests_depth, tests_stencil);
    if (!lc.lost_depth && !lc.lost_stencil) return;
    lost_tests_++;
    if (!lc.first_report) return;
    RLOG("gxm", "a draw tested %s that a scene split dropped on a %dx%d depth surface; it keeps depth and stencil from "
         "its next scene on", lc.lost_depth && lc.lost_stencil ? "depth and stencil" : lc.lost_depth ? "depth" : "stencil",
         target_w_, target_h_);
}

// Whether GXM's two-sided "front" state applies to clockwise primitives in window space (y down), the winding
// sceGxmSetCullMode names. D3D's front faces are clockwise there unless front_ccw (the cull mapping in draw()). The
// stencil probe (hosts/vita/main.cpp) checks which face each state reaches, on a render target and on the back buffer,
// with front_ccw false and true: on a console the front state reaches the clockwise triangles, the ones
// SCE_GXM_CULL_CW removes. front_ccw already carries the render-to-texture flip, so no other target-dependent swap.
constexpr bool kGxmFrontIsClockwise = true;

void GxmDevice::set_stencil(const StencilState* s, bool front_ccw, SceGxmDepthFunc zfunc, bool zwrite, int bias_factor,
                            int bias_units, SceGxmPolygonMode mode) {
    if (!s || !s->enabled || !scene_stencil_) {
        if (!stencil_dirty_) return;
        stencil_state_calls_++;
        if (!state_cache_.stencil_active_set || state_cache_.stencil_two_sided)
            sceGxmSetTwoSidedEnable(ctx_, SCE_GXM_TWO_SIDED_DISABLED);
        sceGxmSetFrontStencilFunc(ctx_, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                  SCE_GXM_STENCIL_OP_KEEP, 0xff, 0xff);
        sceGxmSetFrontStencilRef(ctx_, 0);
        stencil_dirty_ = false;
        state_cache_.stencil_active_set = false;
        state_cache_.stencil_two_sided = false;
        return;
    }
    // Unity's Stencil block gives both faces the same state unless it names Front/Back ops; then two-sided, with
    // D3D's front face (the winding front_ccw says) on whichever GXM state reaches that winding.
    if (stencil_writes(*s)) scene_keep_->stencil_live = true;
    const bool two_sided = !same_stencil_face(s->front, s->back);
    if (state_cache_.stencil_active_set && state_cache_.stencil_two_sided == two_sided &&
        state_cache_.stencil_state.ref == s->ref && state_cache_.stencil_state.read_mask == s->read_mask &&
        state_cache_.stencil_state.write_mask == s->write_mask &&
        same_stencil_face(state_cache_.stencil_state.front, s->front) &&
        same_stencil_face(state_cache_.stencil_state.back, s->back) &&
        (!two_sided || (state_cache_.stencil_front_ccw == front_ccw && state_cache_.back_zfunc == zfunc &&
                        state_cache_.back_zwrite == zwrite && state_cache_.back_bias_factor == bias_factor &&
                        state_cache_.back_bias_units == bias_units && state_cache_.back_poly_mode == mode))) {
        return;
    }
    stencil_state_calls_++;
    const bool was_active = state_cache_.stencil_active_set;
    const bool was_two_sided = was_active && state_cache_.stencil_two_sided;
    const bool d3d_front_clockwise = !front_ccw;
    const bool swap = two_sided && d3d_front_clockwise != kGxmFrontIsClockwise;
    const StencilFace& f = swap ? s->back : s->front;
    const StencilFace& b = swap ? s->front : s->back;
    const bool stencil_fields_same =
        was_active && state_cache_.stencil_two_sided == two_sided &&
        (!two_sided || state_cache_.stencil_front_ccw == front_ccw) &&
        state_cache_.stencil_state.ref == s->ref && state_cache_.stencil_state.read_mask == s->read_mask &&
        state_cache_.stencil_state.write_mask == s->write_mask &&
        same_stencil_face(state_cache_.stencil_state.front, s->front) &&
        same_stencil_face(state_cache_.stencil_state.back, s->back);
    if (!stencil_fields_same) {
        sceGxmSetFrontStencilFunc(ctx_, stencil_func(f.comp), stencil_op(f.fail), stencil_op(f.zfail), stencil_op(f.pass),
                                  s->read_mask, s->write_mask);
        sceGxmSetFrontStencilRef(ctx_, s->ref);
    }
    if (two_sided) {
        if (!was_two_sided) sceGxmSetTwoSidedEnable(ctx_, SCE_GXM_TWO_SIDED_ENABLED);
        if (!stencil_fields_same) {
            sceGxmSetBackStencilFunc(ctx_, stencil_func(b.comp), stencil_op(b.fail), stencil_op(b.zfail),
                                     stencil_op(b.pass), s->read_mask, s->write_mask);
            sceGxmSetBackStencilRef(ctx_, s->ref);
        }
        // Two-sided mode reads every per-face state from the back set for back faces.
        if (!was_two_sided || state_cache_.back_zfunc != zfunc) {
            sceGxmSetBackDepthFunc(ctx_, zfunc);
            state_cache_.back_zfunc = zfunc;
        }
        if (!was_two_sided || state_cache_.back_zwrite != zwrite) {
            sceGxmSetBackDepthWriteEnable(ctx_, zwrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
            state_cache_.back_zwrite = zwrite;
        }
        if (!was_two_sided || state_cache_.back_bias_factor != bias_factor || state_cache_.back_bias_units != bias_units) {
            sceGxmSetBackDepthBias(ctx_, bias_factor, bias_units);
            state_cache_.back_bias_factor = bias_factor;
            state_cache_.back_bias_units = bias_units;
        }
        if (!was_two_sided || state_cache_.back_poly_mode != mode) {
            sceGxmSetBackPolygonMode(ctx_, mode);
            state_cache_.back_poly_mode = mode;
        }
        state_cache_.stencil_front_ccw = front_ccw;
    } else {
        if (!was_active || state_cache_.stencil_two_sided)
            sceGxmSetTwoSidedEnable(ctx_, SCE_GXM_TWO_SIDED_DISABLED);
    }
    state_cache_.stencil_active_set = true;
    state_cache_.stencil_two_sided = two_sided;
    state_cache_.stencil_state = *s;
    stencil_dirty_ = true;
}

bool GxmDevice::clear_quad(SceGxmFragmentProgram* fp, bool write_depth, bool write_stencil, float z, uint8_t s,
                           const float rgba[4]) {
    // A failed colour clear must not leave an earlier proof usable.
    if (fp == clear_fp_color_) opaque_.reset();
    // Each stage's default uniform buffer is reserved and checked on its own; a failed reservation abandons this clear
    // before anything is drawn. True when the triangle was submitted.
    StencilState replace;  // the stencil clear: every pixel the quad covers gets s
    replace.enabled = true;
    replace.ref = s;
    replace.front.pass = replace.back.pass = 2;  // Replace
    sceGxmSetVertexProgram(ctx_, clear_vp_);
    sceGxmSetFragmentProgram(ctx_, fp);
    sceGxmSetCullMode(ctx_, SCE_GXM_CULL_NONE);
    sceGxmSetFrontPolygonMode(ctx_, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontDepthFunc(ctx_, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx_, write_depth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontDepthBias(ctx_, 0, 0);
    state_cache_.stencil_active_set = false;
    set_stencil(write_stencil ? &replace : nullptr, false, SCE_GXM_DEPTH_FUNC_ALWAYS, write_depth, 0, 0,
                SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    void* vub = nullptr;
    void* fub = nullptr;
    int r = sceGxmReserveVertexDefaultUniformBuffer(ctx_, &vub);
    if (r < 0 || !vub) {
        RERROR("gxm", "clear: reserving the vertex uniforms failed: 0x%08x", unsigned(r));
        return false;
    }
    float d = z;
    const int vset = sceGxmSetUniformDataF(vub, clear_depth_param_, 0, 1, &d);
    if (vset < 0) {
        RERROR("gxm", "clear: setting vertex depth uniform failed: 0x%08x", unsigned(vset));
        return false;
    }
    r = sceGxmReserveFragmentDefaultUniformBuffer(ctx_, &fub);
    if (r < 0 || !fub) {
        RERROR("gxm", "clear: reserving the fragment uniforms failed: 0x%08x", unsigned(r));
        return false;
    }
    static const float kZero[4] = {0, 0, 0, 0};
    const int fset = sceGxmSetUniformDataF(fub, clear_color_param_, 0, 4, rgba ? rgba : kZero);
    if (fset < 0) {
        RERROR("gxm", "clear: setting fragment colour uniform failed: 0x%08x", unsigned(fset));
        return false;
    }
    const int stream = sceGxmSetVertexStream(ctx_, 0, clear_vertices_);
    if (stream < 0) {
        RERROR("gxm", "clear: setting vertex stream failed: 0x%08x", unsigned(stream));
        return false;
    }
    r = sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, linear_indices_, 6);
    if (r < 0) {
        RERROR("gxm", "clear: sceGxmDraw failed: 0x%08x", unsigned(r));
        return false;
    }
    const bool alpha_target = !scene_color_ ? !scene_depth_ : is_unorm8_rgba_target(scene_color_->desc.format);
    if (track_alpha_ && fp == clear_fp_color_ && alpha_target && !scissor_on_ && rgba)
        opaque_.clear(viewport_, target_w_, target_h_, d, rgba[3]);
    scene_clears_++;
    if (scene_color_ && fp == clear_fp_color_) scene_color_->last_use = scene_color_->last_write = scene_number_;
    if (scene_depth_ && (write_depth || write_stencil)) scene_depth_->last_use = scene_depth_->last_write = scene_number_;
    if (scene_prof_active_) {
        scene_prof_clears_++;
        if (!gpu_pass_label_.empty() && (scene_prof_passes_.empty() || scene_prof_passes_.back() != gpu_pass_label_))
            scene_prof_passes_.push_back(gpu_pass_label_);
        if (gpu_dump_frame_ >= 0 && (gpu_frame_num_ == gpu_dump_frame_ || gpu_frame_num_ == gpu_dump_frame_ + 1)) {
            char buf[160];
            std::snprintf(buf, sizeof buf, "CLEAR(%s%s%s) pass=%s vp=%d,%d %dx%d", fp == clear_fp_color_ ? "C" : "",
                          write_depth ? "D" : "", write_stencil ? "S" : "", gpu_pass_label_.c_str(), viewport_.x,
                          viewport_.y, viewport_.width, viewport_.height);
            scene_prof_dump_.emplace_back(buf);
        }
    }
    return true;
}

bool GxmDevice::scene_quad(SceGxmFragmentProgram* fp, bool write_depth, bool write_stencil, const float rgba[4]) {
    // The scene's own size: end_scene() may run from bind(), after the bound targets changed.
    const int saved_w = target_w_, saved_h = target_h_;
    target_w_ = scene_color_ ? scene_color_->desc.width : scene_depth_ ? scene_depth_->desc.width : kDisplayWidth;
    target_h_ = scene_color_ ? scene_color_->desc.height : scene_depth_ ? scene_depth_->desc.height : kDisplayHeight;
    const Viewport saved = viewport_;
    const bool saved_scissor = scissor_on_;
    scissor_on_ = false;
    viewport_ = {0, 0, target_w_, target_h_};
    apply_viewport();
    const bool ok = clear_quad(fp, write_depth, write_stencil, 0.0f, 0, rgba);
    reset_scene_state_cache();
    viewport_ = saved;
    scissor_on_ = saved_scissor;
    target_w_ = saved_w;
    target_h_ = saved_h;
    apply_viewport();
    return ok;
}

void GxmDevice::draw_pending_clear() {
    SurfaceKeep* k = scene_keep_;
    if (!k || (!k->depth_pending && !k->stencil_pending)) return;
    const bool d = k->depth_pending && (scene_depth_ || !scene_color_);
    const bool st = k->stencil_pending && scene_stencil_;
    k->depth_pending = k->stencil_pending = false;
    if (!d && !st) return;
    if (scene_quad(clear_fp_depth_, d, st, nullptr)) deferred_drawn_++;
}

void GxmDevice::draw_pending_color() {
    if (!color_pending_) return;
    color_pending_ = false;
    if (!in_scene_) return;
    if (scene_quad(clear_fp_color_, false, false, pending_rgba_)) {
        if (scene_color_) {
            scene_color_->needs_init_clear = false;
            scene_color_->clear_known = true;
            std::memcpy(scene_color_->clear_rgba, pending_rgba_, sizeof pending_rgba_);
        } else if (!scene_depth_) {
            back_clear_.mark_cleared();
        }
    }
}

void GxmDevice::clear(bool color, const float rgba[4], bool depth, float z, bool stencil, uint8_t s) {
    // Depth and stencil clears run only when they change something: the surface may hold values other than GXM's
    // hardware background (depth 0.0f, stencil 0), or the clear value differs from it. Cameras ask for depth 0 and
    // stencil 0 on every clear; skipping no-op depth/stencil clears avoids redundant fullscreen clear quads and keeps
    // stencil state untouched on surfaces without a stencil user.
    bool has_stencil = false;
    SceGxmDepthStencilSurface* ds = nullptr;
    SurfaceKeep* keep = bound_keep(&ds, &has_stencil);
    const bool has_bound_depth = ds != nullptr;
    depth = gxm::clear_depth_needed(keep, has_bound_depth, depth, z);
    stencil = gxm::clear_stencil_needed(keep, has_stencil, stencil, s);
    if (!clear_vp_ || !clear_fp_color_ || !clear_fp_depth_ || (!color && !depth && !stencil)) return;
    const bool full_viewport =
        viewport_.x == 0 && viewport_.y == 0 && viewport_.width == target_w_ && viewport_.height == target_h_;
    if (lazy_clears_) {
        // A render target that holds this colour already, from a full clear with nothing written into it since,
        // stays as it is.
        if (color && color_ && color_->clear_known && std::memcmp(color_->clear_rgba, rgba, sizeof color_->clear_rgba) == 0) {
            color = false;
            repeat_clears_skipped_++;
        }
        // Depth and stencil to the background need no triangle of their own unless they ride on a full colour clear:
        // the next scene starts from the background, or the open one draws the clear before the first draw that uses
        // them (draw_pending_clear).
        if ((depth || stencil) && !(color && full_viewport)) {
            const gxm::DeferredClear dc = gxm::defer_background_clear(keep, in_scene_, depth, z, stencil, s);
            if (dc.depth || dc.stencil) deferred_clears_++;
            if (dc.depth) depth = false;
            if (dc.stencil) stencil = false;
        }
        if (!color && !depth && !stencil) return;
        if (color && full_viewport && !depth && !stencil) {
            // Colour alone over the whole target: pending until something needs it (draw_pending_color). A pending
            // one before it is replaced.
            begin_scene();
            if (!in_scene_) return;
            if (color_pending_) replaced_clears_++;
            opaque_.reset();
            color_pending_ = true;
            std::memcpy(pending_rgba_, rgba, sizeof pending_rgba_);
            if (scene_color_) scene_color_->clear_known = false;
            return;
        }
        if (color_pending_) {
            if (color && full_viewport) {
                color_pending_ = false;  // the full clear below (with depth or stencil on it) replaces it
                replaced_clears_++;
            } else if (color) {
                draw_pending_color();  // a partial clear goes over it, in order
            }
        }
    }
    if (stencil && s != 0) keep_stencil();
    // Depth and stencil clears cover the whole surface: a scene this begins needn't load what they replace. A scene
    // that doesn't begin leaves the surface as it was, so its tracking is put back.
    const bool was_in_scene = in_scene_;
    const SurfaceKeep before = keep ? *keep : SurfaceKeep{};
    if (keep && !was_in_scene) {
        if (depth) keep->depth_live = keep->depth_lost = false;
        if (stencil) keep->stencil_live = keep->stencil_lost = false;
    }
    begin_scene();
    if (!in_scene_) {
        if (keep) *keep = before;
        return;
    }
    // Colour inside the viewport; depth and stencil over the whole target (D3D's ClearDepthStencilView).
    const bool is_backbuffer = !scene_color_ && !scene_depth_;
    const bool has_depth = scene_depth_ || !scene_color_;
    bool clear_depth = depth && has_depth;
    bool clear_stencil = stencil && scene_stencil_;
    // A fresh scene started with ForceLoad=DISABLED already initialized on-chip depth to 0.0f and stencil to 0.
    if (clear_depth && gxm::clear_satisfied_by_scene_start(was_in_scene, scene_loads_, z == 0.0f))
        clear_depth = false;
    if (clear_stencil && gxm::clear_satisfied_by_scene_start(was_in_scene, scene_loads_, s == 0))
        clear_stencil = false;
    const bool valid_clear_z = gxm::BackbufferClear::valid_clear_depth(clear_depth, z);
    const bool needs_back_init = back_clear_.needs_full_clear_for_clear(is_backbuffer, color, full_viewport);
    const bool needs_rt_init =
        scene_color_ && scene_color_->needs_init_clear && !(color && full_viewport) && !color_pending_;
    const bool needs_target_init = needs_back_init || needs_rt_init;
    if (!clear_depth && !clear_stencil && !color && !needs_target_init) return;
    static const float kZero[4] = {0, 0, 0, 0};
    Viewport saved = viewport_;
    bool saved_scissor = scissor_on_;
    scissor_on_ = false;
    // The depth and stencil tracking follows the clear only once its quad is submitted.
    bool depth_stencil_cleared = false;
    bool color_cleared = false;
    auto mark_target_initialized = [&] {
        if (is_backbuffer) back_clear_.mark_cleared();
        else if (scene_color_) scene_color_->needs_init_clear = false;
    };
    auto target_init_pending = [&] {
        return is_backbuffer ? back_clear_.pending() : (scene_color_ && scene_color_->needs_init_clear);
    };
    if (clear_depth || clear_stencil) {
        viewport_ = {0, 0, target_w_, target_h_};
        apply_viewport();
        if (color && full_viewport && valid_clear_z) {
            depth_stencil_cleared = clear_quad(clear_fp_color_, clear_depth, clear_stencil, clear_depth ? z : 0.0f, s, rgba);
            color_cleared = depth_stencil_cleared;
            color = false;
            if (color_cleared) mark_target_initialized();
        } else if (needs_target_init && valid_clear_z) {
            // Merge the target's initial full-surface black clear with the full-target depth/stencil clear.
            depth_stencil_cleared = clear_quad(clear_fp_color_, clear_depth, clear_stencil, clear_depth ? z : 0.0f, s, kZero);
            if (depth_stencil_cleared) mark_target_initialized();
        } else {
            depth_stencil_cleared = clear_quad(clear_fp_depth_, clear_depth, clear_stencil, z, s, rgba);
        }
    }
    if (needs_target_init && target_init_pending()) {
        viewport_ = {0, 0, target_w_, target_h_};
        apply_viewport();
        if (clear_quad(clear_fp_color_, false, false, 0.0f, 0, kZero)) mark_target_initialized();
    }
    if (color && (!needs_target_init || !target_init_pending())) {
        viewport_ = saved;
        apply_viewport();
        color_cleared = clear_quad(clear_fp_color_, false, false, 0.0f, 0, rgba);
        if (color_cleared && full_viewport) mark_target_initialized();
    }
    reset_scene_state_cache();
    if (depth_stencil_cleared && clear_depth && scene_keep_) {
        scene_keep_->depth_live = z != 0.0f;
        scene_keep_->depth_lost = false;
        scene_keep_->depth_pending = false;
    }
    if (depth_stencil_cleared && clear_stencil && scene_keep_) {
        scene_keep_->stencil_live = s != 0;
        scene_keep_->stencil_lost = false;
        scene_keep_->stencil_pending = false;
    }
    if (color_cleared && scene_color_) {
        // What the target holds is known only after a clear of all of it (a partial one of the same colour keeps it).
        GxmTexture* t = scene_color_;
        const bool same = t->clear_known && std::memcmp(t->clear_rgba, rgba, sizeof t->clear_rgba) == 0;
        if (full_viewport) {
            t->clear_known = true;
            std::memcpy(t->clear_rgba, rgba, sizeof t->clear_rgba);
        } else if (!same) {
            t->clear_known = false;
        }
    }
    viewport_ = saved;
    scissor_on_ = saved_scissor;
    apply_viewport();
}

void GxmDevice::set_constants(Stage stage, int slot, const void* data, size_t size) {
    if (slot < 0 || slot >= kSlots) return;
    const int st = int(stage);
    borrowed_mask_[st] &= ~(1u << uint32_t(slot));
    constants_[st][slot].assign(const_storage_[st][slot], data, size, 0, stage == Stage::Fragment);
}

void GxmDevice::set_constants_versioned(Stage stage, int slot, const void* data, size_t size,
                                        uint64_t content_version) {
    if (slot < 0 || slot >= kSlots) return;
    const int st = int(stage);
    borrowed_mask_[st] &= ~(1u << uint32_t(slot));
    constants_[st][slot].assign(const_storage_[st][slot], data, size, content_version, stage == Stage::Fragment);
}

void GxmDevice::set_constants_borrowed(Stage stage, int slot, const void* data, size_t size,
                                       uint64_t content_version) {
    if (slot < 0 || slot >= kSlots) return;
    const int st = int(stage);
    if (!data || !size) {
        borrowed_mask_[st] &= ~(1u << uint32_t(slot));
        constants_[st][slot].assign(const_storage_[st][slot], data, size, content_version, stage == Stage::Fragment);
        return;
    }
    borrowed_mask_[st] |= (1u << uint32_t(slot));
    constants_[st][slot].assign_borrowed(data, size, content_version);
}

void GxmDevice::set_texture(Stage stage, int slot, Texture* t) {
    if (slot >= 0 && slot < kSlots) {
        auto* nt = static_cast<GxmTexture*>(t);
        auto& cur = textures_[int(stage)][slot];
        if (cur != nt) {
            cur = nt;
            state_cache_.draw.on_texture_bound(int(stage), slot);
        }
    }
}

void GxmDevice::set_sampler(Stage stage, int slot, const Sampler& s) {
    if (slot >= 0 && slot < kSlots) {
        const uint32_t k = pack_sampler_key(s);
        if (sampler_keys_[int(stage)][slot] != k) {
            samplers_[int(stage)][slot] = s;
            sampler_keys_[int(stage)][slot] = k;
            state_cache_.draw.on_sampler_bound(int(stage), slot);
        }
    }
}

void GxmDevice::set_constants_borrowed_batch(const BorrowedCB* cbs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const BorrowedCB& c = cbs[i];
        if (c.slot < 0 || c.slot >= kSlots) continue;
        const int st = int(c.stage);
        if (!c.data || !c.size) {
            borrowed_mask_[st] &= ~(1u << uint32_t(c.slot));
            constants_[st][c.slot].assign(const_storage_[st][c.slot], c.data, c.size, c.version,
                                          c.stage == Stage::Fragment);
        } else {
            borrowed_mask_[st] |= (1u << uint32_t(c.slot));
            constants_[st][c.slot].assign_borrowed(c.data, c.size, c.version);
        }
    }
}

void GxmDevice::set_texture_and_sampler(Stage stage, int tex_slot, Texture* t, int smp_slot, const Sampler& s) {
    const int st = int(stage);
    if (tex_slot >= 0 && tex_slot < kSlots) {
        auto* nt = static_cast<GxmTexture*>(t);
        auto& cur = textures_[st][tex_slot];
        if (cur != nt) {
            cur = nt;
            state_cache_.draw.on_texture_bound(st, tex_slot);
        }
    }
    if (smp_slot >= 0 && smp_slot < kSlots) {
        const uint32_t k = pack_sampler_key(s);
        if (sampler_keys_[st][smp_slot] != k) {
            samplers_[st][smp_slot] = s;
            sampler_keys_[st][smp_slot] = k;
            state_cache_.draw.on_sampler_bound(st, smp_slot);
        }
    }
}

void GxmDevice::set_textures_and_samplers_batch(const BoundTexture* items, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const BoundTexture& it = items[i];
        const int st = int(it.stage);
        if (it.tex_slot >= 0 && it.tex_slot < kSlots) {
            auto* nt = static_cast<GxmTexture*>(it.tex);
            auto& cur = textures_[st][it.tex_slot];
            if (cur != nt) {
                cur = nt;
                state_cache_.draw.on_texture_bound(st, it.tex_slot);
            }
        }
        if (it.smp_slot >= 0 && it.smp_slot < kSlots) {
            const uint32_t k = pack_sampler_key(it.sampler);
            if (sampler_keys_[st][it.smp_slot] != k) {
                samplers_[st][it.smp_slot] = it.sampler;
                sampler_keys_[st][it.smp_slot] = k;
                state_cache_.draw.on_sampler_bound(st, it.smp_slot);
            }
        }
    }
}

// All transient allocations must precede begin_scene(): ring pressure may end
// the previous scene. Reserve one contiguous span so a wrap cannot overwrite
// another buffer of this draw. Explicit bindings override automatic camera data.
bool GxmDevice::upload_secondary_camera(gxm::SecondaryUpload& upload, size_t declared_bytes) {
    upload.address = nullptr;
    const size_t psz = upload.payload_size();
    const size_t step = align_up(psz, 64);
    const size_t span = std::max(step, declared_bytes);
    auto* ptr = transient(span + 48);
    if (!ptr) return false;
    ptr += (64 - (uintptr_t(ptr) & 63)) & 63;
    std::memcpy(ptr, upload.payload_data(), psz);
    upload.address = ptr;
    upload.epoch = transient_wrap_epoch_;
    return true;
}

bool GxmDevice::prepare_secondary(const DrawCall& c, GxmProgram* vs, GxmProgram* ps, bool& identity_skin) {
    // Common fast path (~90%+ of rigid/UI draws): single vertex u_PerCamera secondary buffer,
    // no explicit uniform_buffers chain, and no fragment secondary buffers.
    if (!c.uniform_buffers && ps->uniform_buffers.empty() && vs->uniform_buffers.size() == 1 && vs->per_camera &&
        vs->uniform_buffers[0].slot == 1) {
        const auto& b = vs->uniform_buffers[0];
        auto& upload = secondary_[0][1];
        upload.camera(vs->serial, b.bytes, vs->camera_copies, constants_[0]);
        if (upload.current(transient_wrap_epoch_) &&
            gxm::secondary_span_fits(upload.address, transient_mem_.ptr, transient_mem_.size, b.bytes)) {
            return true;
        }
        return upload_secondary_camera(upload, b.bytes);
    }
    return prepare_secondary_slow(c, vs, ps, identity_skin);
}

bool GxmDevice::prepare_secondary_slow(const DrawCall& c, GxmProgram* vs, GxmProgram* ps, bool& identity_skin) {
    size_t need = 0, need_span = 0, all = 0, all_span = 0;
    for (int s = 0; s < 2; ++s) {
        auto* p = s ? ps : vs;
        for (const auto& b : p->uniform_buffers) {
            auto& upload = secondary_[s][b.slot];
            auto* src = c.uniform_buffers;
            while (src && (src->stage != p->stage || src->slot != b.slot)) src = src->next;
            if (src) {
                if (!src->data || !src->size || src->size > b.bytes) return false;
                if (src->size > gxm::SecondaryUpload::kDirectStreamThreshold) upload.assign_direct(src->data, src->size);
                else upload.assign(src->data, src->size);
            } else if (b.slot == 1 && p->per_camera) {
                upload.camera(p->serial, b.bytes, p->camera_copies, constants_[s]);
            } else if (b.slot == 0 && p->skin_palette) {
                // CPU-deformed and rigid draws use the same program, with a
                // single identity influence supplied by the defaults stream.
                static constexpr float identity[] = {1,0,0,0, 0,1,0,0, 0,0,1,0};
                identity_skin = true;
                upload.assign(identity, sizeof identity);
            } else {
                return false;  // never read a previous draw's binding
            }
            if (upload.current(transient_wrap_epoch_) &&
                !gxm::secondary_span_fits(upload.address, transient_mem_.ptr, transient_mem_.size, b.bytes))
                upload.address = nullptr;
            const size_t step = align_up(upload.payload_size(), 64);
            all_span = std::max(all_span, all + b.bytes);
            all += step;
            if (!upload.current(transient_wrap_epoch_)) {
                need_span = std::max(need_span, need + b.bytes);
                need += step;
            }
        }
    }
    const size_t req = gxm::secondary_transient_request(transient_head_, transient_mem_.size, need, need_span, all,
                                                        all_span);
    if (!req) return true;
    auto* ptr = transient(req);  // ring allocations are already 16-byte aligned
    if (!ptr) return false;
    ptr += (64 - (uintptr_t(ptr) & 63)) & 63;
    for (int s = 0; s < 2; ++s) {
        for (const auto& b : (s ? ps : vs)->uniform_buffers) {
            auto& upload = secondary_[s][b.slot];
            if (upload.current(transient_wrap_epoch_)) continue;
            auto& other = secondary_[0][b.slot];
            if (s && vs->uniform_buffer(b.slot) && other.current(transient_wrap_epoch_) && other.same_payload(upload) &&
                gxm::secondary_span_fits(other.address, transient_mem_.ptr, transient_mem_.size, b.bytes)) {
                upload.address = other.address;
            } else {
                const size_t psz = upload.payload_size();
                std::memcpy(ptr, upload.payload_data(), psz);
                upload.address = ptr;
                ptr += align_up(psz, 64);
            }
            upload.epoch = transient_wrap_epoch_;
        }
    }
    return true;
}

const void* GxmDevice::expand_line_strip(const void* indices, bool index32, uint32_t& count) {
    if (count < 2) return nullptr;
    const size_t n = size_t(count - 1) * 2;
    uint8_t* p = transient(n * (index32 ? 4 : 2));
    if (!p) return nullptr;
    if (index32) {
        const auto* in = static_cast<const uint32_t*>(indices);
        auto* out = reinterpret_cast<uint32_t*>(p);
        for (uint32_t i = 0; i + 1 < count; i++) {
            out[2 * i] = in[i];
            out[2 * i + 1] = in[i + 1];
        }
    } else {
        const auto* in = static_cast<const uint16_t*>(indices);
        auto* out = reinterpret_cast<uint16_t*>(p);
        for (uint32_t i = 0; i + 1 < count; i++) {
            out[2 * i] = in[i];
            out[2 * i + 1] = in[i + 1];
        }
    }
    count = uint32_t(n);
    return p;
}

bool GxmDevice::apply_uniform_fallbacks(uint8_t* dst, int stage, const std::vector<GxmProgram::Uniform>& list) {
    for (const GxmProgram::Uniform& u : list) {
        if (u.slot < 0 || u.slot >= kSlots) continue;
        const ConstSlot& slot = constants_[stage][u.slot];
        const size_t bsz = slot.size();
        const uint8_t* bdata = slot.data();
        if (u.elements == 1) {
            const size_t at = size_t(u.offset);
            if (at < bsz) {
                const unsigned floats = std::min<unsigned>(u.floats, unsigned((bsz - at) / 4));
                if (floats) {
                    const int rc =
                        sceGxmSetUniformDataF(dst, u.param, 0, floats, reinterpret_cast<const float*>(bdata + at));
                    if (rc < 0) return false;
                }
            }
            continue;
        }
        for (unsigned e = 0; e < u.elements; e++) {
            const size_t at = size_t(u.offset) + size_t(e) * 16;
            if (at >= bsz) break;
            const unsigned floats = std::min<unsigned>(u.floats, unsigned((bsz - at) / 4));
            if (floats) {
                const int rc = sceGxmSetUniformDataF(dst, u.param, e * u.floats, floats,
                                                     reinterpret_cast<const float*>(bdata + at));
                if (rc < 0) return false;
            }
        }
    }
    return true;
}

const GxmProgram::CrossPlan& GxmDevice::resolve_cross_plan(GxmProgram* v, const GxmProgram* f) {
    if (!v->cross_plan_cache) {
        v->cross_plan_cache = std::make_unique<GxmProgram::CrossPlanCache>();
    }
    auto& cc = *v->cross_plan_cache;
    if (cc.entries[cc.last].layout.ps_serial == f->serial) {
        return cc.entries[cc.last];
    }
    for (int idx = 0; idx < GxmProgram::CrossPlanCache::kCap; ++idx) {
        if (idx != int(cc.last) && cc.entries[idx].layout.ps_serial == f->serial) {
            cc.last = uint8_t(idx);
            return cc.entries[idx];
        }
    }
    uint8_t slot_idx = cc.next;
    if (slot_idx == cc.last && cc.entries[slot_idx].layout.ps_serial != 0) {
        slot_idx = uint8_t((slot_idx + 1u) & (GxmProgram::CrossPlanCache::kCap - 1u));
    }
    cc.next = uint8_t((slot_idx + 1u) & (GxmProgram::CrossPlanCache::kCap - 1u));
    cc.last = slot_idx;

    GxmProgram::CrossPlan& plan = cc.entries[slot_idx];
    plan.layout = gxm::CrossUniformLayout{};
    plan.layout.ps_serial = f->serial;
    plan.fallback_uniforms.clear();

    for (const GxmProgram::CrossUniform& u : v->cross_uniforms) {
        const ProgramLayout::Constant* found = nullptr;
        for (const ProgramLayout::Constant& kc : f->constants) {
            if (kc.name == u.name) found = &kc;
        }
        if (!found) {
            static int warned = 0;
            if (warned++ < 16)
                RWARN("gxm",
                      "vertex uniform %s is in neither its own nor its fragment program's reflection data: "
                      "it reads 0",
                      u.name.c_str());
            continue;
        }
        if (found->slot < 0 || found->slot >= kSlots || found->offset < 0) continue;
        // As the fallback uniforms: an array of narrower elements is one element per 16-byte register.
        const bool by_element = u.array > 1 && u.components < 4;
        const unsigned elements = by_element ? std::min(u.array, unsigned((found->bytes + 15) / 16)) : 1;
        const unsigned per = by_element ? u.components : std::min(u.components * u.array, unsigned(found->bytes / 4));
        if (per == 0 || elements == 0) continue;
        plan.layout.frag_slot_mask |= (1u << uint32_t(found->slot));

        const SceGxmParameterType ptype = sceGxmProgramParameterGetType(u.param);
        int direct_f32_dst = -1;
        int direct_f16_dst = -1;
        if (elements == 1 && per <= 64 && found->offset <= 65535 && per * 4u <= 65535u &&
            v->default_uniform_bytes > 0) {
            if (ptype == SCE_GXM_PARAMETER_TYPE_F32) {
                direct_f32_dst = gxm::probe_direct_f32_uniform(
                    v->default_uniform_bytes, per, [&](void* dst, unsigned count, const float* src) {
                        return sceGxmSetUniformDataF(dst, u.param, 0, count, src) >= 0;
                    });
            } else if (ptype == SCE_GXM_PARAMETER_TYPE_F16) {
                direct_f16_dst = gxm::probe_direct_f16_uniform(
                    v->default_uniform_bytes, per, [&](void* dst, unsigned count, const float* src) {
                        return sceGxmSetUniformDataF(dst, u.param, 0, count, src) >= 0;
                    });
            }
        }
        if (direct_f32_dst >= 0 && direct_f32_dst <= 65535) {
            gxm::DirectUniform du;
            du.dst_off = uint16_t(direct_f32_dst);
            du.src_off = uint16_t(found->offset);
            du.bytes = uint16_t(per * 4u);
            du.slot = uint8_t(found->slot);
            plan.layout.direct_uniforms.push_back(du);
        } else if (direct_f16_dst >= 0 && direct_f16_dst <= 65535) {
            gxm::DirectF16Uniform hu;
            hu.dst_off = uint16_t(direct_f16_dst);
            hu.src_off = uint16_t(found->offset);
            hu.floats = uint16_t(per);
            hu.slot = uint8_t(found->slot);
            plan.layout.direct_f16_uniforms.push_back(hu);
        } else {
            plan.fallback_uniforms.push_back({u.param, found->slot, found->offset, per, elements});
        }
    }
    plan.layout.finalize(v->default_uniform_bytes, v->direct_uniforms, v->direct_f16_uniforms,
                         !v->fallback_uniforms.empty() || !plan.fallback_uniforms.empty());
    return plan;
}

bool GxmDevice::pack_uniforms_slow(int s, const GxmProgram* p, void* gpu_dst, bool dst_is_cached,
                                   const GxmProgram::CrossPlan* cross_plan, bool direct_stream_failed) {
    const size_t ub_bytes = p->default_uniform_bytes;
    auto fill_buf = [&](uint8_t* dst) -> bool {
        const bool use_zero_gaps = cross_plan ? cross_plan->layout.ub_use_zero_gaps : p->ub_use_zero_gaps;
        bool full_zero = !use_zero_gaps || direct_stream_failed;
        bool copied_f32 = false;
        if (!full_zero) {
            if (p->direct_f16_uniforms.empty() && (!cross_plan || cross_plan->layout.direct_f16_uniforms.empty())) {
                copied_f32 = gxm::stream_direct_f32(dst, p->direct_uniforms, constants_[s]) &&
                             (!cross_plan ||
                              gxm::stream_direct_f32(dst, cross_plan->layout.direct_uniforms, constants_[1]));
                full_zero = !copied_f32;
            } else if (!gxm::direct_uniforms_all_fit(p->direct_uniforms, p->direct_f16_uniforms, constants_[s])) {
                full_zero = true;
            } else if (cross_plan && !gxm::direct_uniforms_all_fit(cross_plan->layout.direct_uniforms,
                                                                   cross_plan->layout.direct_f16_uniforms,
                                                                   constants_[1])) {
                full_zero = true;
            }
        }
        if (full_zero) {
            std::memset(dst, 0, ub_bytes);
        } else {
            const auto& gaps = cross_plan ? cross_plan->layout.zero_gaps : p->zero_gaps;
            for (const gxm::ZeroGap& gap : gaps) {
                std::memset(dst + gap.off, 0, gap.bytes);
            }
        }
        if (copied_f32) return true;
        gxm::copy_direct_f32_uniforms(dst, p->direct_uniforms, constants_[s]);
        gxm::copy_direct_f16_uniforms(dst, p->direct_f16_uniforms, constants_[s]);
        if (!p->fallback_uniforms.empty() && !apply_uniform_fallbacks(dst, s, p->fallback_uniforms)) return false;
        if (cross_plan) {
            gxm::copy_direct_f32_uniforms(dst, cross_plan->layout.direct_uniforms, constants_[1]);
            gxm::copy_direct_f16_uniforms(dst, cross_plan->layout.direct_f16_uniforms, constants_[1]);
            if (!cross_plan->fallback_uniforms.empty() &&
                !apply_uniform_fallbacks(dst, 1, cross_plan->fallback_uniforms))
                return false;
        }
        return true;
    };
    if (dst_is_cached) {
        return fill_buf(static_cast<uint8_t*>(gpu_dst));
    }
    alignas(16) uint8_t stack_buf[2048];
    if (ub_bytes <= sizeof(stack_buf)) {
        if (!fill_buf(stack_buf)) return false;
        std::memcpy(gpu_dst, stack_buf, ub_bytes);
        return true;
    }
    return fill_buf(static_cast<uint8_t*>(gpu_dst));
}

void GxmDevice::log_draw_error(const char* kind, int stage, unsigned index, int rc) {
    static int errors = 0;
    if (errors++ >= 8) return;
    if (stage >= 0) {
        RERROR("gxm", "%s (%s, unit=%u) failed: 0x%08x; draw skipped", kind, stage == 0 ? "vertex" : "fragment", index,
               unsigned(rc));
    } else {
        RERROR("gxm", "%s (index=%u) failed: 0x%08x; draw skipped", kind, index, unsigned(rc));
    }
}

void GxmDevice::record_scene_prof_draw(const GxmProgram* ps, const PipelineState& st, const BlendState& blend,
                                       SceGxmPrimitiveType prim, uint32_t total) {
    if (scene_prof_draws_ == 0 && scene_prof_clears_ > 0) {
        // The scene's first draw: the clears before it were made for this pass (gpu_set_pass_label).
        scene_prof_passes_.clear();
        scene_prof_stage_ = gpu_stage_depth_ > 0 ? gpu_open_stage_ : GpuStage::Frame;
    }
    if (!gpu_pass_label_.empty() && (scene_prof_passes_.empty() || scene_prof_passes_.back() != gpu_pass_label_))
        scene_prof_passes_.push_back(gpu_pass_label_);
    scene_prof_draws_++;
    const uint32_t tris = (prim == SCE_GXM_PRIMITIVE_TRIANGLES) ? (total / 3) : 0;
    scene_prof_tris_ += tris;
    if (st.stencil.enabled) scene_prof_stencil_draws_++;
    if (gpu_dump_frame_ >= 0 && (gpu_frame_num_ == gpu_dump_frame_ || gpu_frame_num_ == gpu_dump_frame_ + 1)) {
        const GxmTexture* t0_tex = nullptr;
        int t_count = int(ps->samplers.size());
        if (!ps->samplers.empty()) {
            int sl = ps->samplers[0].slot;
            if (sl >= 0 && sl < kSlots) t0_tex = textures_[1][sl];
        }
        char buf[256];
        std::snprintf(buf, sizeof buf,
                      "#%u pass=%s ps=%s blend=%c mask=%x zt=%d zw=%d st=%d tris=%u tex=%d(%dx%d%s) vp=%dx%d",
                      scene_prof_draws_, gpu_pass_label_.c_str(), ps->debug_name.empty() ? "?" : ps->debug_name.c_str(),
                      blend.enabled() ? (ps->blend_override ? 'P' : 'B') : 'O', unsigned(blend.write_mask),
                      int(st.ztest), int(st.zwrite), int(st.stencil.enabled), tris, t_count,
                      t0_tex ? t0_tex->desc.width : 0, t0_tex ? t0_tex->desc.height : 0,
                      t0_tex ? (t0_tex->tiled ? "T" : (t0_tex->swizzled ? "S" : "L")) : "-", viewport_.width,
                      viewport_.height);
        scene_prof_dump_.emplace_back(buf);
    }
}

void GxmDevice::draw(const DrawCall& c) {
    struct BorrowedGuard {
        GxmDevice* dev;
        ~BorrowedGuard() {
            if (dev->borrowed_mask_[0] | dev->borrowed_mask_[1]) dev->clear_borrowed_constants();
        }
    } borrowed_guard{this};
    auto* vs = gxm::select_draw_vertex_program(static_cast<GxmProgram*>(c.vs), c);
    auto* ps = static_cast<GxmProgram*>(c.ps);
    if (!vs || !ps || !c.index_count || lost_) return;
    if (__builtin_expect(!skip_draws_.empty(), 0)) {
        for (const std::string& part : skip_draws_)
            if (ps->debug_name.find(part) != std::string::npos) {
                skipped_draws_++;
                return;
            }
    }

    // Indices first, before the scene: a line strip's expansion takes transient memory, and
    // getting it may end the scene in progress (to wait for older draws that read the ring).
    const void* indices;
    bool index32 = c.index32;
    uint32_t count = c.index_count;
    GxmBuffer* ib = nullptr;
    if (c.index_buffer) {
        ib = static_cast<GxmBuffer*>(c.index_buffer);
        if (!ib->base) return;
        indices = ib->base + size_t(c.first_index) * (index32 ? 4 : 2);
    } else {
        if (uint64_t(c.first_index) + count > 65536) return;
        indices = linear_indices_ + c.first_index;
        index32 = false;
    }
    if (__builtin_expect(c.topology == Topology::LineStrip, 0)) {
        // GXM has no line strips: expanded to lines, at the indices' own width.
        indices = expand_line_strip(indices, index32, count);
        if (!indices) return;
    }
    if (!c.instance_count || c.instance_count > max_instances(count)) return;
    const SceGxmIndexFormat ifmt = index32 ? SCE_GXM_INDEX_FORMAT_U32 : SCE_GXM_INDEX_FORMAT_U16;

    const bool secondary = !vs->uniform_buffers.empty() || !ps->uniform_buffers.empty();
    bool identity_skin = false;
    if (secondary && !prepare_secondary(c, vs, ps, identity_skin)) return;
    if (stencil_writes(c.state.stencil)) keep_stencil();
    begin_scene();
    if (!in_scene_) return;
    if (color_pending_) draw_pending_color();
    if (back_clear_.needs_full_clear_for_draw(!scene_color_ && !scene_depth_)) {
        static const float kZero[4] = {0, 0, 0, 0};
        if (!clear_vp_ || !clear_fp_color_ || !scene_quad(clear_fp_color_, false, false, kZero)) return;
        back_clear_.mark_cleared();
    }
    if (scene_color_ && scene_color_->needs_init_clear) {
        static const float kZero[4] = {0, 0, 0, 0};
        if (!clear_vp_ || !clear_fp_color_ || !scene_quad(clear_fp_color_, false, false, kZero)) return;
        scene_color_->needs_init_clear = false;
    }
    if (scene_keep_ && (scene_keep_->depth_pending || scene_keep_->stencil_pending)) {
        // A deferred background clear is drawn before the first draw whose result depends on it or that writes what
        // it clears: a depth test other than Always, a depth write, or any stencil use.
        const bool has_depth = scene_depth_ || !scene_color_;
        const bool uses_depth = has_depth && ((c.state.ztest != 0 && c.state.ztest != 8) || c.state.zwrite);
        const bool uses_stencil = scene_stencil_ && c.state.stencil.enabled;
        if (gxm::pending_clear_needed(scene_keep_, uses_depth, uses_stencil)) draw_pending_clear();
    }
    if (scene_color_) scene_color_->clear_known = false;
    scene_draws_++;
    const bool prof = gxm_profile_window();
    const double t0 = prof ? platform::now() : 0.0;
    uint8_t fallback_stream_of[17];
    const uint8_t* stream_of = nullptr;
    uint8_t gxm_stream_count = 0;
    SceGxmVertexProgram* vp = nullptr;
    bool vp_resolved = false;
    bool vp_fast_hit = false;
    if (vs->vp_cache && GxmProgram::VpCache::cacheable(c)) {
        const uint32_t vp_hdr = GxmProgram::VpCache::make_header(c, index32, identity_skin);
        const auto* bound_e = static_cast<const GxmProgram::VpCache::Entry*>(
            state_cache_.draw.bound_vp_entry(vs, vs->vp_cache->version));
        if (bound_e && bound_e->matches_hdr(c, vp_hdr)) {
            vp = bound_e->vp;
            stream_of = bound_e->stream_of;
            gxm_stream_count = bound_e->gxm_stream_count;
            vp_resolved = true;
            vp_fast_hit = (vp != nullptr && vp == state_cache_.vp);
        }
    }
    if (!vp_resolved) {
        const GxmProgram::VpCache::Entry* remembered_e = nullptr;
        vp = vertex_program(vs, c, index32, identity_skin, fallback_stream_of, stream_of, gxm_stream_count,
                            &remembered_e);
        if (vp && remembered_e && vs->vp_cache) state_cache_.draw.record_vp(vs, remembered_e, vs->vp_cache->version);
        else state_cache_.draw.invalidate_vp();
    }
    const uint64_t raw_blend_key = gxm::pack_blend_key(c.state.blend);
    BlendState blend;
    SceGxmFragmentProgram* fp = nullptr;
    const bool fp_fast_hit = state_cache_.draw.match_fp(ps, vs, raw_blend_key, fp_cache_epoch_);
    if (fp_fast_hit) {
        blend = state_cache_.draw.fp_effective_blend;
        fp = state_cache_.fp;
    } else {
        blend = ps->blend_override ? draw_blend(ps, c.state.blend) : c.state.blend;
        fp = fragment_program(ps, vs, blend);
    }
    const double t1 = prof ? platform::now() : 0.0;
    if (prof) gxm_t_patch_ += t1 - t0;
    if (!vp || !fp) return;
    gfx::Counters& ctr = counters();
    uint64_t state_calls = 0;
    if (!vp_fast_hit && state_cache_.vp != vp) {
        sceGxmSetVertexProgram(ctx_, vp);
        state_cache_.vp = vp;
        state_cache_.ub[0].clear();
        state_calls++;
        if (prof) gxm_vp_sets_++;
    }
    if (!fp_fast_hit) {
        if (state_cache_.fp != fp) {
            sceGxmSetFragmentProgram(ctx_, fp);
            state_cache_.fp = fp;
            state_cache_.ub[1].clear();
            state_calls++;
            if (prof) gxm_fp_sets_++;
        }
        state_cache_.draw.record_fp(ps, vs, raw_blend_key, fp_cache_epoch_, blend);
    }

    if (secondary) {
        for (int s = 0; s < 2; ++s) {
            for (const auto& b : (s ? ps : vs)->uniform_buffers) {
                const void* ptr = secondary_[s][b.slot].address;
                auto& bound = state_cache_.secondary[s][b.slot];
                if (bound == ptr) continue;
                const int r = s ? sceGxmSetFragmentUniformBuffer(ctx_, b.slot, ptr)
                                : sceGxmSetVertexUniformBuffer(ctx_, b.slot, ptr);
                if (r < 0) return;
                bound = ptr;
                ++state_calls;
            }
        }
    }

    // Pipeline state (cached per scene, with a single-key fast path for both non-stencil and stencil draws).
    const PipelineState& st = c.state;
    uint32_t bias_f_bits = 0, bias_u_bits = 0;
    std::memcpy(&bias_f_bits, &st.offset_factor, 4);
    std::memcpy(&bias_u_bits, &st.offset_units, 4);
    const bool front_ccw = effective_front_ccw(st.front_ccw);
    // front_ccw has no hardware effect when culling is off and stencil is disabled.
    const uint32_t eff_ccw = (st.cull != 0 || st.stencil.enabled) ? uint32_t(front_ccw) : 0u;
    const uint32_t raster_key = uint32_t(st.cull) | (uint32_t(st.ztest) << 8) | (uint32_t(uint8_t(c.topology)) << 16) |
                                (eff_ccw << 20) | (uint32_t(st.zwrite) << 21) |
                                (uint32_t(st.scissor) << 22) | (uint32_t(st.stencil.enabled) << 23);
    SceGxmPrimitiveType prim;
    SceGxmDepthFunc zfunc;
    bool zwrite;
    if (state_cache_.draw.match_raster(raster_key, bias_f_bits, bias_u_bits, st.stencil)) {
        prim = state_cache_.prim;
        zfunc = state_cache_.zfunc;
        zwrite = state_cache_.zwrite;
    } else {
        SceGxmCullMode cull = SCE_GXM_CULL_NONE;
        // D3D: front faces are clockwise on the target unless front_ccw. GXM culls by winding in
        // window space with the same y flip in the viewport.
        if (st.cull == 2) cull = front_ccw ? SCE_GXM_CULL_CW : SCE_GXM_CULL_CCW;
        else if (st.cull == 1) cull = front_ccw ? SCE_GXM_CULL_CCW : SCE_GXM_CULL_CW;
        if (!state_cache_.cull_set || state_cache_.cull != cull) {
            sceGxmSetCullMode(ctx_, cull);
            state_cache_.cull = cull;
            state_cache_.cull_set = true;
            state_calls++;
        }
        const bool has_depth = scene_depth_ || !scene_color_;
        zfunc = has_depth && st.ztest != 0 ? depth_func(st.ztest) : SCE_GXM_DEPTH_FUNC_ALWAYS;
        zwrite = has_depth && st.zwrite;
        if (!state_cache_.zfunc_set || state_cache_.zfunc != zfunc) {
            sceGxmSetFrontDepthFunc(ctx_, zfunc);
            state_cache_.zfunc = zfunc;
            state_cache_.zfunc_set = true;
            state_calls++;
        }
        if (!state_cache_.zwrite_set || state_cache_.zwrite != zwrite) {
            sceGxmSetFrontDepthWriteEnable(ctx_, zwrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
            state_cache_.zwrite = zwrite;
            state_cache_.zwrite_set = true;
            state_calls++;
        }
        const int bias_factor = bias_f_bits ? int(st.offset_factor) : 0;
        const int bias_units = bias_u_bits ? int(st.offset_units) : 0;
        if (!state_cache_.bias_set || state_cache_.bias_factor != bias_factor || state_cache_.bias_units != bias_units) {
            sceGxmSetFrontDepthBias(ctx_, bias_factor, bias_units);
            state_cache_.bias_factor = bias_factor;
            state_cache_.bias_units = bias_units;
            state_cache_.bias_set = true;
            state_calls++;
        }
        if (st.scissor != scissor_on_) {
            scissor_on_ = st.scissor;
            viewport_clip_dirty_ = true;
            state_calls++;
        }
        prim = SCE_GXM_PRIMITIVE_TRIANGLES;
        SceGxmPolygonMode mode = SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
        if (c.topology == Topology::Lines || c.topology == Topology::LineStrip) {
            prim = SCE_GXM_PRIMITIVE_LINES;
            mode = SCE_GXM_POLYGON_MODE_LINE;
        } else if (c.topology == Topology::Points) {
            prim = SCE_GXM_PRIMITIVE_POINTS;
            mode = SCE_GXM_POLYGON_MODE_POINT;
        }
        if (!state_cache_.poly_set || state_cache_.poly_mode != mode) {
            sceGxmSetFrontPolygonMode(ctx_, mode);
            state_cache_.poly_mode = mode;
            state_cache_.poly_set = true;
            state_calls++;
        }
        if (__builtin_expect(st.stencil.enabled || stencil_dirty_, 0)) {
            const size_t stencil_before = stencil_state_calls_;
            set_stencil(&st.stencil, front_ccw, zfunc, zwrite, bias_factor, bias_units, mode);
            if (stencil_state_calls_ != stencil_before) state_calls++;
        }
        state_cache_.prim = prim;
        state_cache_.draw.record_raster(raster_key, bias_f_bits, bias_u_bits, st.stencil);
    }
    if (__builtin_expect(viewport_clip_dirty_, 0)) apply_viewport();
    if (state_calls) ctr.state_changes += state_calls;
    if (scene_keep_) {
        if (scene_keep_->depth_lost || scene_keep_->stencil_lost)
            check_lost(zfunc != SCE_GXM_DEPTH_FUNC_ALWAYS && zfunc != SCE_GXM_DEPTH_FUNC_NEVER,
                       scene_stencil_ && stencil_reads(st.stencil));
        if (zwrite && !scene_keep_->depth_live) scene_keep_->depth_live = true;
    }
    const double t2 = prof ? platform::now() : 0.0;
    if (prof) gxm_t_state_ += t2 - t1;

    // Constants: skip sceGxmReserve*DefaultUniformBuffer and packing when the same program's
    // constant slots match what is already bound in this scene; otherwise reserve from GXM's
    // fast default uniform ring and stream direct F32 uniforms straight into `ub` in 1 pass
    // (delegating cached/F16/zero-gap/fallback packs to cold out-of-line pack_uniforms_slow).
    for (int s = 0; s < 2; s++) {
        GxmProgram* p = s == 0 ? vs : ps;
        const size_t ub_bytes = p->default_uniform_bytes;
        if (!ub_bytes) continue;
        const bool cross = s == 0 && !p->cross_uniforms.empty();
        const GxmProgram::CrossPlan* cross_plan = cross ? &resolve_cross_plan(p, ps) : nullptr;
        const uint64_t aux_serial = cross ? ps->serial : 0u;
        const uint8_t own_nslots = p->used_slot_count;
        const uint8_t cross_nslots = cross_plan ? cross_plan->layout.frag_used_slot_count : 0u;
        const uint8_t total_nslots = uint8_t(own_nslots + cross_nslots);
        gxm::BoundUbState& bound_ub = state_cache_.ub[s];

        uint64_t cur_keys[gxm::BoundUbState::kMaxTrackedSlots];
        if (!cross && own_nslots == 1) {
            const uint64_t key0 = constants_[s][p->used_slots[0]].cache_key;
            if (bound_ub.matches1(p->serial, key0)) {
                if (prof) gxm_ub_skip_++;
                continue;
            }
            cur_keys[0] = key0;
        } else if (total_nslots <= gxm::BoundUbState::kMaxTrackedSlots) {
            uint8_t k = 0;
            for (uint8_t i = 0; i < own_nslots; i++) cur_keys[k++] = constants_[s][p->used_slots[i]].cache_key;
            if (cross_plan) {
                for (uint8_t i = 0; i < cross_nslots; i++)
                    cur_keys[k++] = constants_[1][cross_plan->layout.frag_used_slots[i]].cache_key;
            }
            if (bound_ub.matches(p->serial, cur_keys, total_nslots, aux_serial)) {
                if (prof) gxm_ub_skip_++;
                continue;
            }
        }

        void* ub = nullptr;
        int r = s == 0 ? sceGxmReserveVertexDefaultUniformBuffer(ctx_, &ub)
                       : sceGxmReserveFragmentDefaultUniformBuffer(ctx_, &ub);
        if (prof) gxm_ub_bytes_[s] += ub_bytes;
        if (__builtin_expect(r < 0 || !ub, 0)) {
            // Without its uniforms the draw would read garbage: abandoned, nothing drawn.
            bound_ub.clear();
            log_draw_error("reserving uniforms", s, 0, r);
            return;
        }
        bool packed_ok = false;
        if (__builtin_expect(p->ub_pack_cache_eligible, 0)) {
            if (!p->ub_pack_cache) {
                p->ub_pack_cache = std::make_unique<gxm::UbPackCache>();
                p->ub_pack_cache->init(ub_bytes);
            }
            auto& pc = *p->ub_pack_cache;
            const uint8_t* cached = pc.find(cur_keys, own_nslots);
            if (!cached) {
                cached = pc.pack_into_slot(cur_keys, own_nslots, [&](uint8_t* dst_cached) -> bool {
                    return pack_uniforms_slow(s, p, dst_cached, /*dst_is_cached=*/true, nullptr, false);
                });
            }
            if (cached) {
                std::memcpy(ub, cached, ub_bytes);
                packed_ok = true;
            }
        } else {
            const bool direct_uncached_ok =
                cross_plan ? cross_plan->layout.ub_direct_uncached_ok : p->ub_direct_uncached_ok;
            if (__builtin_expect(direct_uncached_ok, 1)) {
                auto* out = static_cast<uint8_t*>(ub);
                if (gxm::stream_direct_f32(out, p->direct_uniforms, constants_[s]) &&
                    (!cross_plan || gxm::stream_direct_f32(out, cross_plan->layout.direct_uniforms, constants_[1]))) {
                    packed_ok = true;
                }
            }
            if (__builtin_expect(!packed_ok, 0)) {
                packed_ok = pack_uniforms_slow(s, p, ub, /*dst_is_cached=*/false, cross_plan, direct_uncached_ok);
            }
        }
        if (__builtin_expect(!packed_ok, 0)) {
            bound_ub.clear();
            log_draw_error("packing uniforms", s, 0, -1);
            return;
        }
        if (!cross && own_nslots == 1) bound_ub.set1(p->serial, cur_keys[0]);
        else bound_ub.set(p->serial, cur_keys, total_nslots, aux_serial);
        ctr.cb_uploads++;
        if (prof) gxm_ub_pack_++;
    }
    const double t3 = prof ? platform::now() : 0.0;
    if (prof) gxm_t_uniforms_ += t3 - t2;

    // Textures, each with its sampler's state (cached per unit within the scene).
    // Check state_cache_.tex/smp_key with raw_smp_key first so cache hits never read cold
    // GxmTexture metadata (desc.format, is_cube, swizzled, is_pot, linear_strided, levels).
    static const Sampler kDefaultSampler{};
    static const uint32_t kDefaultSamplerKey = pack_sampler_key(kDefaultSampler);
    for (int s = __builtin_expect(vs->samplers.empty(), 1) ? 1 : 0; s < 2; ++s) {
        GxmProgram* p = s == 0 ? vs : ps;
        if (p->samplers.empty()) continue;
        if (p->tex_fast_eligible &&
            state_cache_.draw.textures_unchanged_sig(s, p, p->tex_layout_sig, p->used_tex_mask, p->used_smp_mask)) {
            continue;
        }
        for (const GxmProgram::Sampler& sm : p->samplers) {
            GxmTexture* t = sm.slot >= 0 && sm.slot < kSlots ? textures_[s][sm.slot] : nullptr;
            const bool valid_ss = sm.sampler_slot >= 0 && sm.sampler_slot < kSlots;
            const uint32_t raw_smp_key = valid_ss ? sampler_keys_[s][sm.sampler_slot] : kDefaultSamplerKey;
            GxmTexture* eff = (t && (t->mem || t->sampleable_depth)) ? t : fallback_texture_.get();
            // state_cache_.tex is cleared on scene start and on any texture update/evict/release,
            // so a match (including fallback_texture_) already has valid memory, last_use == scene_number_,
            // and ever_used == true.
            if (sm.unit < kSlots && state_cache_.tex[s][sm.unit] == eff &&
                state_cache_.smp_key[s][sm.unit] == raw_smp_key) {
                continue;
            }
            t = eff;
            const bool force_point = is_paletted(t->desc.format) || is_depth(t->desc.format);
            const bool allow_wrap = !t->is_cube && (t->swizzled || (t->is_pot && !t->linear_strided));
            const uint32_t eff_smp_key =
                gxm::effective_gxm_sampler_key(raw_smp_key, force_point, allow_wrap, t->levels > 1);
            if (sm.unit < kSlots && state_cache_.tex[s][sm.unit] == t &&
                gxm::effective_gxm_sampler_key(state_cache_.smp_key[s][sm.unit], force_point, allow_wrap,
                                               t->levels > 1) == eff_smp_key) {
                state_cache_.smp_key[s][sm.unit] = raw_smp_key;
                continue;
            }
            if (t->needs_init_clear && t->mem) {
                std::memset(t->mem.ptr, 0, t->mem.size);
                t->needs_init_clear = false;
            }
            if (t->last_use != scene_number_) t->last_use = scene_number_;
            if (!t->ever_used) t->ever_used = true;
            if (!t->sampler_applied || t->applied_sampler_key != eff_smp_key) {
                const Sampler& smp = valid_ss ? samplers_[s][sm.sampler_slot] : kDefaultSampler;
                SceGxmTextureFilter f =
                    (force_point || smp.filter == Filter::Point) ? SCE_GXM_TEXTURE_FILTER_POINT
                                                                 : SCE_GXM_TEXTURE_FILTER_LINEAR;
                // LINEAR_STRIDED textures share min_filter bits with stride_low; MagFilter sets both min & mag.
                if (!t->linear_strided) sceGxmTextureSetMinFilter(&t->tex, f);
                sceGxmTextureSetMagFilter(&t->tex, f);
                // Between levels: Unity's Trilinear blends the two nearest, Point and Bilinear take the nearest one.
                if (t->levels > 1)
                    sceGxmTextureSetMipFilter(&t->tex, smp.filter == Filter::Trilinear
                                                           ? SCE_GXM_TEXTURE_MIP_FILTER_ENABLED
                                                           : SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
                if (sceGxmTextureSetUAddrMode(&t->tex, allow_wrap ? addr_mode(smp.wrap_u) : SCE_GXM_TEXTURE_ADDR_CLAMP) <
                    0)
                    sceGxmTextureSetUAddrMode(&t->tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
                if (sceGxmTextureSetVAddrMode(&t->tex, allow_wrap ? addr_mode(smp.wrap_v) : SCE_GXM_TEXTURE_ADDR_CLAMP) <
                    0)
                    sceGxmTextureSetVAddrMode(&t->tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
                t->applied_sampler_key = eff_smp_key;
                t->sampler_applied = true;
            }
            const int tr = s == 0 ? sceGxmSetVertexTexture(ctx_, sm.unit, &t->tex)
                                  : sceGxmSetFragmentTexture(ctx_, sm.unit, &t->tex);
            if (__builtin_expect(tr < 0, 0)) {
                if (sm.unit < kSlots) {
                    state_cache_.tex[s][sm.unit] = nullptr;
                    state_cache_.smp_key[s][sm.unit] = 0;
                }
                state_cache_.draw.clear_textures_program(s);
                log_draw_error("binding texture", s, unsigned(sm.unit), tr);
                return;
            }
            if (prof) gxm_tex_sets_++;
            if (sm.unit < kSlots) {
                state_cache_.tex[s][sm.unit] = t;
                state_cache_.smp_key[s][sm.unit] = raw_smp_key;
            }
            ctr.texture_binds++;
        }
        if (p->tex_fast_eligible) {
            state_cache_.draw.mark_textures_clean(s, p, p->used_tex_mask, p->used_smp_mask, p->tex_layout_sig);
        } else {
            state_cache_.draw.clear_textures_program(s);
        }
    }
    const double t4 = prof ? platform::now() : 0.0;
    if (prof) gxm_t_textures_ += t4 - t3;

    // Streams, moved to the base vertex (GXM has no base-vertex parameter).
    const bool has_base_vertex = (c.base_vertex != 0);
    for (unsigned g = 0; g < gxm_stream_count; g++) {
        const uint8_t cs = stream_of[g];
        const void* ptr = nullptr;
        if (cs == 16) {
            ptr = default_attribs_;
        } else {
            const VertexStream& vs_s = c.streams[cs];
            auto* b = static_cast<GxmBuffer*>(vs_s.buffer);
            if (!b || !b->base) return;
            if (b->last_use != scene_number_) b->last_use = scene_number_;
            ptrdiff_t off = ptrdiff_t(vs_s.offset);
            if (__builtin_expect(has_base_vertex, 0) && !vs_s.instanced)
                off += ptrdiff_t(c.base_vertex) * ptrdiff_t(vs_s.stride);
            ptr = b->base + off;
        }
        if (state_cache_.vstreams[g] != ptr) {
            const int sr = sceGxmSetVertexStream(ctx_, g, ptr);
            if (__builtin_expect(sr < 0, 0)) {
                state_cache_.vstreams[g] = nullptr;
                log_draw_error("setting vertex stream", -1, g, sr);
                return;
            }
            state_cache_.vstreams[g] = ptr;
            ctr.state_changes++;
            if (prof) gxm_stream_sets_++;
        }
    }
    if (ib && ib->last_use != scene_number_) ib->last_use = scene_number_;
    const uint32_t total = count * c.instance_count;
    int r = c.instance_count > 1 ? sceGxmDrawInstanced(ctx_, prim, ifmt, indices, total, count)
                                 : sceGxmDraw(ctx_, prim, ifmt, indices, count);
    if (prof) {
        const double t5 = platform::now();
        gxm_t_draw_ += t5 - t4;
        const double us = (t5 - t0) * 1e6;
        gxm_draw_hist_[us < 5 ? 0 : us < 10 ? 1 : us < 20 ? 2 : us < 50 ? 3 : us < 100 ? 4 : 5]++;
        gxm_profile_draws_++;
    }
    if (__builtin_expect(scene_prof_active_, 0)) {
        record_scene_prof_draw(ps, st, blend, prim, total);
    }
    if (__builtin_expect(r < 0, 0)) {
        opaque_.reset();
        log_draw_error("sceGxmDraw", -1, 0, r);
        return;
    }
    if (__builtin_expect(track_alpha_, 0)) opaque_.draw(blend);  // draw_blend includes the program override and the draw's write mask.
    if (color_) {
        if (color_->last_use != scene_number_) color_->last_use = scene_number_;
        if (color_->last_write != scene_number_) color_->last_write = scene_number_;
        if (!color_->ever_used) color_->ever_used = true;
    }
    if (depth_) {
        if (depth_->last_use != scene_number_) depth_->last_use = scene_number_;
        if (depth_->last_write != scene_number_) depth_->last_write = scene_number_;
        if (!depth_->ever_used) depth_->ever_used = true;
    }
    draws_++;
    ctr.draws++;
}

bool GxmDevice::draw_indexed_ranges(const DrawCall& c, const DrawIndexRange* ranges, size_t range_count) {
    struct BorrowedGuard {
        GxmDevice* dev;
        ~BorrowedGuard() {
            if (dev->borrowed_mask_[0] | dev->borrowed_mask_[1]) dev->clear_borrowed_constants();
        }
    } borrowed_guard{this};
    if (!ranges || !range_count || lost_) return false;
    const bool dumping = scene_prof_active_ && gpu_dump_frame_ >= 0 &&
                         (gpu_frame_num_ == gpu_dump_frame_ || gpu_frame_num_ == gpu_dump_frame_ + 1);
    if (range_count == 1 || c.instance_count != 1 || !c.index_buffer || c.topology == Topology::LineStrip || dumping) {
        if (range_count > 1 && (borrowed_mask_[0] | borrowed_mask_[1])) materialize_borrowed_constants();
        return Device::draw_indexed_ranges(c, ranges, range_count);
    }
    size_t first = 0;
    while (first < range_count && !ranges[first].index_count) ++first;
    if (first >= range_count) return false;
    DrawCall head = c;
    head.first_index = ranges[first].first_index;
    head.index_count = ranges[first].index_count;
    if (!draw_checked(head) || !in_scene_) return false;
    auto* ib = static_cast<GxmBuffer*>(c.index_buffer);
    if (!ib || !ib->base) return false;
    const size_t stride = c.index32 ? 4u : 2u;
    const SceGxmIndexFormat ifmt = c.index32 ? SCE_GXM_INDEX_FORMAT_U32 : SCE_GXM_INDEX_FORMAT_U16;
    const SceGxmPrimitiveType prim = state_cache_.prim;
    const bool prof = gxm_profile_window();
    gfx::Counters& ctr = counters();
    for (size_t i = first + 1; i < range_count; ++i) {
        const uint32_t count = ranges[i].index_count;
        if (!count) continue;
        const double t0 = prof ? platform::now() : 0.0;
        const void* indices = ib->base + size_t(ranges[i].first_index) * stride;
        const int r = sceGxmDraw(ctx_, prim, ifmt, indices, count);
        if (prof) {
            const double t1 = platform::now();
            gxm_t_draw_ += t1 - t0;
            const double us = (t1 - t0) * 1e6;
            gxm_draw_hist_[us < 5 ? 0 : us < 10 ? 1 : us < 20 ? 2 : us < 50 ? 3 : us < 100 ? 4 : 5]++;
            gxm_profile_draws_++;
        }
        if (r < 0) {
            static int errors = 0;
            opaque_.reset();
            if (errors++ < 8) RERROR("gxm", "sceGxmDraw failed: 0x%08x", unsigned(r));
            return false;
        }
        if (scene_prof_active_) {
            scene_prof_draws_++;
            if (prim == SCE_GXM_PRIMITIVE_TRIANGLES) scene_prof_tris_ += count / 3;
            if (c.state.stencil.enabled) scene_prof_stencil_draws_++;
        }
        scene_draws_++;
        draws_++;
        ctr.draws++;
    }
    return true;
}

// --- frame -----------------------------------------------------------------------------------

void GxmDevice::present(int vsync) {
    // The back buffer gets a scene even if nothing drew into it this frame, so the display
    // queue's synchronisation sees it written. The renderer's target and viewport stay.
    GxmTexture *c = color_, *d = depth_;
    Viewport vp = viewport_;
    if (lost_) {
        // Nothing reaches the display any more; keep the frame rate's pace.
        sceKernelDelayThread(SceUInt(16667 * std::max(1, vsync)));
        return;
    }
    if (in_scene_ && (scene_color_ || scene_depth_)) end_scene();
    if (!in_scene_ && back_clear_.needs_present_scene(back_drawn_)) {
        bind(nullptr, nullptr);
        begin_scene();
    }
    if (in_scene_ && color_pending_) draw_pending_color();
    if (in_scene_ && back_clear_.needs_full_clear_for_draw(!scene_color_ && !scene_depth_) && clear_vp_ && clear_fp_color_) {
        static const float kZero[4] = {0, 0, 0, 0};
        if (scene_quad(clear_fp_color_, false, false, kZero)) back_clear_.mark_cleared();
    }
    if (in_scene_ && !end_scene()) {
        bind(c, d);
        viewport_ = vp;
        return;
    }
    // Frame ended on the back buffer: its depth and stencil never persist across present().
    discard_depth_stencil(nullptr);
    // During a failed cold boot the display ring still contains its initial opaque black.
    if (g_common_dialog_active && !clear_vp_) back_clear_.mark_cleared();
    if (!back_clear_.pending()) {
        // CommonDialog must update strictly outside a GXM scene and before queueing the display flip.
        const bool trophy_dialog = trophy::is_setup_running();
        if (trophy_dialog || g_common_dialog_active) {
            SceCommonDialogUpdateParam up{};
            up.renderTarget.colorFormat = SCE_GXM_COLOR_FORMAT_A8B8G8R8;
            up.renderTarget.surfaceType = SCE_GXM_COLOR_SURFACE_LINEAR;
            up.renderTarget.width = kDisplayWidth;
            up.renderTarget.height = kDisplayHeight;
            up.renderTarget.strideInPixels = kDisplayStride;
            up.renderTarget.colorSurfaceData = display_data_[back_];
            up.renderTarget.depthSurfaceData = display_depth_data_;
            up.displaySyncObject = display_sync_[back_];
            sceCommonDialogUpdate(&up);
            if (trophy_dialog) trophy::poll_setup();
        }
        sceGxmPadHeartbeat(&display_surface_[back_], display_sync_[back_]);
        DisplayData dd{display_data_[back_], vsync};
        // The queue holds two flips; with vsync the third waits here for a vblank.
        const double t0 = platform::now();
        int r = sceGxmDisplayQueueAddEntry(display_sync_[front_], display_sync_[back_], &dd);
        add_gpu_wait(platform::now() - t0);
        if (r < 0) {
            // Not queued: the display keeps its buffer, and the next frame draws into this one again.
            static int errors = 0;
            if (errors++ < 8) RERROR("gxm", "sceGxmDisplayQueueAddEntry failed: 0x%08x; frame not shown", unsigned(r));
        } else {
            back_drawn_ = false;
            front_ = back_;
            back_ = (back_ + 1) % kDisplayBuffers;
        }
    }
    back_clear_.on_present();
    // The transient memory this frame used is fenced by its last scene.
    if (transient_head_ != transient_frame_start_) {
        transient_frames_.push_back({{transient_frame_start_, transient_head_}, ended_scenes_});
        transient_frame_start_ = transient_head_;
    }
    transient_wrap_epoch_++;
    renamed_frame_bytes_ = 0;
    frame_index_++;
    if (heaps_[0]) heaps_[0]->set_frame(frame_index_);
    collect_retired();
    if (heaps_[0] && cdram_reclaim_cfg_.target_kernel_free > 0 && heaps_[0]->has_empty_shared()) {
        const size_t kfree = query_kernel_cdram_free();
        if (kfree < cdram_reclaim_cfg_.target_kernel_free) {
            const size_t need = cdram_reclaim_cfg_.target_kernel_free - kfree;
            const size_t released = heaps_[0]->trim_empty_shared(
                need, frame_index_, kTrimEmptyBlockIdleFrames, /*include_upload_reserve=*/false);
            if (released > 0) {
                const size_t kfree_after = query_kernel_cdram_free();
                RLOG("gxm",
                     "CDRAM headroom trim released %.1f MiB of empty shared block(s) (kern_free %.1f -> %.1f MiB)",
                     double(released) / 1048576.0, double(kfree) / 1048576.0,
                     kfree_after == SIZE_MAX ? -1.0 : double(kfree_after) / 1048576.0);
            }
        }
    }
    if (heaps_[1]) {
        const bool oom_requested = g_lpddr_reclaim_requested.exchange(false, std::memory_order_acq_rel);
        size_t released = 0;
        size_t kfree_user = SIZE_MAX;
        {
            std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
            heaps_[1]->set_frame(frame_index_);
            if (heaps_[1]->has_empty_shared()) {
                kfree_user = query_kernel_user_free();
                if (oom_requested) {
                    released = heaps_[1]->trim_empty_shared(SIZE_MAX, frame_index_, /*idle_frames=*/0,
                                                            /*include_upload_reserve=*/true);
                } else if (kfree_user < gxm::kLpddrTrimUserHeadroom) {
                    const size_t need = gxm::kLpddrTrimUserHeadroom - kfree_user;
                    released = heaps_[1]->trim_empty_shared(need, frame_index_, gxm::kLpddrTrimIdleFrames,
                                                            /*include_upload_reserve=*/false);
                }
            }
        }
        if (released > 0) {
            const size_t kfree_after = query_kernel_user_free();
            RLOG("gxm",
                 "LPDDR headroom trim released %.1f MiB of empty shared block(s) (kernel user free %.1f -> %.1f MiB)",
                 double(released) / 1048576.0, kfree_user == SIZE_MAX ? -1.0 : double(kfree_user) / 1048576.0,
                 kfree_after == SIZE_MAX ? -1.0 : double(kfree_after) / 1048576.0);
        }
    }
    bind(c, d);
    viewport_ = vp;
}

bool GxmDevice::read_pixels(Texture* tex, int x, int y, int width, int height, std::vector<uint8_t>& rgba) {
    auto* t = static_cast<GxmTexture*>(tex);
    const uint8_t* base;
    size_t stride;
    int tw, th;
    bool bgra = false;
    bool r8 = false;
    bool opaque_alpha = false;
    if (lost_) return false;
    if (t) {
        if (!t->mem || (t->swizzled && is_block(t->desc.format))) return false;
        if (t->desc.format == Format::R8) {
            r8 = true;
        } else if (t->desc.format == Format::RGBA8 || t->desc.format == Format::RGBA8_SRGB) {
        } else if (t->desc.format == Format::RGBX8) {
            opaque_alpha = true;
        } else if (t->desc.format == Format::BGRA8 || t->desc.format == Format::BGRA8_SRGB) {
            bgra = true;
        } else {
            return false;
        }
        base = t->mem.ptr;
        stride = t->stride;
        tw = t->desc.width;
        th = t->desc.height;
    } else {
        // The frame being drawn, or (between a present and the next frame's first draw) the
        // one just presented, as a screenshot after the frame would expect.
        base = static_cast<const uint8_t*>(display_data_[back_drawn_ ? back_ : front_]);
        stride = size_t(kDisplayStride) * 4;
        tw = kDisplayWidth;
        th = kDisplayHeight;
    }
    if (x < 0 || y < 0 || width <= 0 || height <= 0 || x + width > tw || y + height > th) return false;
    if (t && t->needs_init_clear && !(in_scene_ && scene_color_ == t && color_pending_)) {
        rgba.assign(size_t(width) * size_t(height) * 4, 0);
        if (r8 || opaque_alpha) {
            const size_t n = size_t(width) * size_t(height);
            for (size_t i = 0; i < n; ++i) rgba[i * 4 + 3] = 255;
        }
        return true;
    }
    // Only render targets and the display are written by the GPU. A plain texture's memory is
    // what the CPU uploaded, read as it is, with no scene run on anything.
    const bool gpu_written = !t || t->is_color_target;
    if (gpu_written) {
        if (vita3k_readback_sync_) {
            if (!finish()) return false;  // everything drawn so far
            // Vita3K keeps rendered surfaces in host memory and copies one back to guest memory only
            // after the guest touched it and a scene on it ended. So: touch it, run an empty scene
            // on that target (its colour loads and stores unchanged), finish.
            const size_t bytes = t ? t->mem.size : stride * size_t(th);
            for (size_t o = 0; o < bytes; o += 4096) (void)static_cast<const volatile uint8_t*>(base)[o];
            GxmTexture *c = color_, *d = depth_;
            Viewport vp = viewport_;
            const int saved_back = back_;
            const bool saved_drawn = back_drawn_;
            // The screen between a present and the next draw is the presented buffer: its sync
            // scenes run without the display's sync object and don't count as drawing the frame.
            const bool presented = !t && !back_drawn_;
            if (presented) back_ = front_;
            bind(t, nullptr);
            // Vita3K's copy is asynchronous and lands after a later scene on the surface ends:
            // two empty scenes with a short pause after each.
            bool ok = true;
            for (int i = 0; i < kReadbackScenes && ok; i++) {
                begin_scene(presented);
                ok = in_scene_ && finish();
                sceKernelDelayThread(20000);
            }
            back_ = saved_back;
            back_drawn_ = saved_drawn;
            bind(c, d);
            viewport_ = vp;
            if (!ok) return false;
        } else if (!t) {
            // Backbuffer readback on real PS Vita hardware: finish everything drawn so far.
            // CDRAM (SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW) is uncached, so the completed
            // display buffer is immediately visible to the CPU after finish()'s acquire fence.
            if (!finish()) return false;
        } else {
            // RenderTexture readback on real PS Vita hardware (uncached CDRAM/LPDDR):
            // - If this target is currently open in an active scene, finish() to flush & wait.
            // - If a prior ended scene rendered to it and hasn't finished yet, wait for its write
            //   fence (without splitting an unrelated open scene when possible; fallback to finish()).
            // - If its last_write fence is already done (e.g. a double-buffered ping-pong RT rendered
            //   on the previous frame), skip finish() completely for zero-stall readback.
            const bool active_target = in_scene_ && scene_color_ == t;
            if (active_target) {
                if (!finish()) return false;
            } else if (t->last_write && !fence_done(t->last_write)) {
                if (!in_scene_) {
                    if (!finish()) return false;
                } else if (!wait_fence(t->last_write)) {
                    if (!finish()) return false;
                }
            }
        }
    }
    rgba.resize(size_t(width) * size_t(height) * 4);
    const size_t bpp = r8 ? 1 : 4;
    if (t && t->tiled) {
        const size_t tiles_per_row = t->tile_stride_px >> 5;
        for (int r = 0; r < height; r++) {
            uint8_t* dst = &rgba[size_t(r) * size_t(width) * 4];
            const size_t py = size_t(y + r);
            const size_t ty = py >> 5;
            const size_t ly = py & 31u;
            for (int i = 0; i < width; ) {
                const size_t px = size_t(x + i);
                const size_t tx = px >> 5;
                const size_t lx = px & 31u;
                const size_t run = std::min(size_t(width - i), size_t(32u - lx));
                const uint8_t* src = base + ((ty * tiles_per_row + tx) * 1024u + ly * 32u + lx) * bpp;
                if (r8) {
                    for (size_t k = 0; k < run; k++) {
                        uint8_t* out = dst + size_t(i + k) * 4;
                        out[0] = src[k];
                        out[1] = 0;
                        out[2] = 0;
                        out[3] = 255;
                    }
                } else {
                    uint8_t* out = dst + size_t(i) * 4;
                    std::memcpy(out, src, run * 4);
                    if (bgra)
                        for (size_t k = 0; k < run; k++) std::swap(out[k * 4], out[k * 4 + 2]);
                    if (opaque_alpha)
                        for (size_t k = 0; k < run; k++) out[k * 4 + 3] = 255;
                }
                i += int(run);
            }
        }
        return true;
    }
    if (t && t->swizzled) {
        for (int r = 0; r < height; r++) {
            uint8_t* dst = &rgba[size_t(r) * size_t(width) * 4];
            for (int i = 0; i < width; i++) {
                const uint8_t* src = base + gxm::swizzle_index_ref(uint32_t(x + i), uint32_t(y + r), uint32_t(tw),
                                                                   uint32_t(th)) * bpp;
                if (r8) {
                    dst[i * 4 + 0] = src[0];
                    dst[i * 4 + 1] = 0;
                    dst[i * 4 + 2] = 0;
                    dst[i * 4 + 3] = 255;
                } else {
                    std::memcpy(dst + size_t(i) * 4, src, 4);
                    if (bgra) std::swap(dst[i * 4], dst[i * 4 + 2]);
                    if (opaque_alpha) dst[i * 4 + 3] = 255;
                }
            }
        }
        return true;
    }
    for (int r = 0; r < height; r++) {
        uint8_t* dst = &rgba[size_t(r) * size_t(width) * 4];
        if (r8) {
            // Single-channel R8 target: expand as (r, 0, 0, 1), matching D3D11 read_pixels.
            const uint8_t* src = base + size_t(y + r) * stride + size_t(x);
            for (int i = 0; i < width; i++) {
                dst[i * 4 + 0] = src[i];
                dst[i * 4 + 1] = 0;
                dst[i * 4 + 2] = 0;
                dst[i * 4 + 3] = 255;
            }
        } else {
            const uint8_t* src = base + size_t(y + r) * stride + size_t(x) * 4;
            std::memcpy(dst, src, size_t(width) * 4);
            if (bgra)
                for (int i = 0; i < width; i++) std::swap(dst[i * 4], dst[i * 4 + 2]);
            if (opaque_alpha)
                for (int i = 0; i < width; i++) dst[i * 4 + 3] = 255;
        }
    }
    return true;
}

void GxmDevice::copy_texture(Texture* s, Texture* d) {
    auto* src = static_cast<GxmTexture*>(s);
    auto* dst = static_cast<GxmTexture*>(d);
    if (!src || !dst || src == dst || !src->mem || !dst->mem) return;
    src->ever_used = true;
    dst->ever_used = true;
    counters().copies++;
    const bool active_in_scene = in_scene_ && (scene_color_ == src || scene_depth_ == src ||
                                               scene_color_ == dst || scene_depth_ == dst);
    if (active_in_scene || (vita3k_readback_sync_ && (src->is_color_target || dst->is_color_target))) {
        if (!finish()) return;
    } else {
        const uint64_t need_fence = std::max(src->last_write, dst->last_use);
        if (need_fence && !fence_done(need_fence)) {
            if (!in_scene_ || !wait_fence(need_fence)) {
                if (!finish()) return;
            }
        }
    }
    // Invalidate after syncing so a flushed deferred clear on dst cannot re-arm clear_known before the copy.
    dst->clear_known = false;
    if (dst == scene_color_) opaque_.reset();
    const bool same_layout = src->swizzled == dst->swizzled && src->tiled == dst->tiled &&
                             src->texel_offset == dst->texel_offset &&
                             (!src->tiled || src->tile_stride_px == dst->tile_stride_px);
    if (!same_layout && (is_block(src->desc.format) || is_block(dst->desc.format) || is_paletted(src->desc.format) ||
                         is_paletted(dst->desc.format) || src->desc.format != dst->desc.format))
        return;
    if (src->needs_init_clear) {
        std::memset(src->mem.ptr, 0, src->mem.size);
        src->needs_init_clear = false;
    }
    const bool covers_dst =
        src->desc.width >= dst->desc.width && src->desc.height >= dst->desc.height &&
        src->desc.format == dst->desc.format && (!same_layout || src->mem.size >= dst->mem.size);
    if (dst->needs_init_clear) {
        if (!covers_dst) std::memset(dst->mem.ptr, 0, dst->mem.size);
        dst->needs_init_clear = false;
    }
    if (same_layout) {
        if (src->swizzled || src->tiled || !src->stride || !dst->stride) {
            copy_to_device(dst->mem.ptr, src->mem.ptr, std::min(src->mem.size, dst->mem.size));
            return;
        }
        if (src->texel_offset) std::memcpy(dst->mem.ptr, src->mem.ptr, src->texel_offset);
        const int rows = std::min(src->desc.height, dst->desc.height);
        if (src->stride == dst->stride) {
            copy_to_device(dst->mem.ptr + dst->texel_offset, src->mem.ptr + src->texel_offset,
                           src->stride * size_t(rows));
            return;
        }
        size_t row = std::min(src->stride, dst->stride);
        for (int y = 0; y < rows; y++)
            std::memcpy(dst->mem.ptr + dst->texel_offset + size_t(y) * dst->stride,
                        src->mem.ptr + src->texel_offset + size_t(y) * src->stride, row);
        return;
    }
    const size_t bpp = format_bytes(src->desc.format);
    const int w = std::min(src->desc.width, dst->desc.width);
    const int h = std::min(src->desc.height, dst->desc.height);
    auto pixel_ptr = [bpp](GxmTexture* g, int x, int y) -> uint8_t* {
        if (g->tiled) {
            const size_t tiles_per_row = g->tile_stride_px >> 5;
            const size_t ti = (size_t(y) >> 5) * tiles_per_row + (size_t(x) >> 5);
            return g->mem.ptr + (ti * 1024u + (size_t(y) & 31u) * 32u + (size_t(x) & 31u)) * bpp;
        }
        if (g->swizzled) {
            return g->mem.ptr +
                   gxm::swizzle_index_ref(uint32_t(x), uint32_t(y), uint32_t(g->desc.width), uint32_t(g->desc.height)) *
                       bpp;
        }
        return g->mem.ptr + size_t(y) * g->stride + size_t(x) * bpp;
    };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) std::memcpy(pixel_ptr(dst, x, y), pixel_ptr(src, x, y), bpp);
}

void GxmDevice::gpu_frame_begin(int frame) {
    if (!gpu_profile_enabled_ || gpu_frame_active_) return;
    gpu_frame_active_ = true;
    gpu_frame_num_ = frame;
    gpu_frame_start_ = platform::now();
    gpu_frame_gpu_sum_ms_ = 0.0f;
    gpu_start_counters_ = counters();
    std::memset(gpu_stage_ms_, 0, sizeof gpu_stage_ms_);
    gpu_stage_depth_ = 0;
    gpu_pass_label_.clear();
}

void GxmDevice::gpu_set_pass_label(const char* label) {
    if (!gpu_profile_enabled_) return;
    const char* s = label ? label : "";
    // gpu-split gives each pass its own scene. A scene that has only cleared so far goes on with the next pass instead:
    // a clear is made just before the pass that draws on the target (a camera's buffer cleared before the camera's
    // label is set), and ending it there would profile a scene of its own, with the whole target's load and store,
    // that a run without the profile doesn't make. The scene is that pass's.
    // The scene's first draw then names it after its own pass and stage (draw()); a scene that ends with only clears
    // keeps the label it cleared under.
    if (gpu_profile_split_ && gpu_sync_window_active() && in_scene_ && scene_prof_active_ && scene_prof_draws_ > 0 &&
        gpu_pass_label_ != s) {
        end_scene();
    }
    gpu_pass_label_ = s;
}

void GxmDevice::gpu_stage_begin(GpuStage stage) {
    if (!gpu_profile_enabled_ || !gpu_frame_active_) return;
    if (gpu_stage_depth_ == 0) {
        if (gpu_profile_split_ && gpu_sync_window_active() && in_scene_ && scene_prof_active_ &&
            scene_prof_draws_ > 0 && scene_prof_stage_ != stage) {
            end_scene();  // as for labels, a scene with only clears so far goes on with the stage that draws next
        }
        gpu_open_stage_ = stage;
        gpu_stage_start_ = platform::now();
    }
    gpu_stage_depth_++;
}

void GxmDevice::gpu_stage_end(GpuStage stage) {
    if (!gpu_profile_enabled_ || !gpu_frame_active_ || gpu_stage_depth_ <= 0) return;
    gpu_stage_depth_--;
    if (gpu_stage_depth_ == 0 && gpu_open_stage_ == stage) {
        if (!gpu_profile_sync_) {
            const int idx = int(stage);
            if (idx >= 0 && idx < int(GpuStage::Count))
                gpu_stage_ms_[idx] += float((platform::now() - gpu_stage_start_) * 1000.0);
        }
    }
}

void GxmDevice::gpu_frame_end() {
    if (!gpu_profile_enabled_ || !gpu_frame_active_) return;
    const bool in_sync_win = gpu_sync_window_active();
    if (in_sync_win && in_scene_) end_scene();
    const double now = platform::now();
    if (gpu_stage_depth_ > 0) {
        if (!gpu_profile_sync_) {
            const int idx = int(gpu_open_stage_);
            if (idx >= 0 && idx < int(GpuStage::Count))
                gpu_stage_ms_[idx] += float((now - gpu_stage_start_) * 1000.0);
        }
        gpu_stage_depth_ = 0;
    }
    if (!gpu_profile_sync_ || in_sync_win) {
        GpuFrameTiming row;
        row.frame = gpu_frame_num_;
        for (int i = 0; i < int(GpuStage::Count); i++) row.stage_ms[i] = gpu_stage_ms_[i];
        row.stage_ms[int(GpuStage::Frame)] =
            gpu_profile_sync_ ? gpu_frame_gpu_sum_ms_ : float((now - gpu_frame_start_) * 1000.0);
        const Counters& end = counters();
        row.draws = uint32_t(end.draws - gpu_start_counters_.draws);
        row.rt_switches = uint32_t(end.rt_switches - gpu_start_counters_.rt_switches);
        row.state_changes = uint32_t(end.state_changes - gpu_start_counters_.state_changes);
        row.texture_binds = uint32_t(end.texture_binds - gpu_start_counters_.texture_binds);
        row.cb_uploads = uint32_t(end.cb_uploads - gpu_start_counters_.cb_uploads);
        row.copies = uint32_t(end.copies - gpu_start_counters_.copies);
        gpu_completed_.push_back(row);
        if (in_sync_win) {
            gxm_sync_frames_++;
            gxm_sync_gpu_sum_ms_ += gpu_frame_gpu_sum_ms_;
            gxm_sync_tot_sum_ms_ += (now - gpu_frame_start_) * 1000.0;
        }
    }
    gpu_frame_active_ = false;
}

void GxmDevice::gpu_collect_timings(std::vector<GpuFrameTiming>& out, bool flush) {
    if (!gpu_profile_enabled_) return;
    if (!gpu_completed_.empty()) {
        out.insert(out.end(), gpu_completed_.begin(), gpu_completed_.end());
        gpu_completed_.clear();
    }
    if (flush && !gxm_profile_logged_ && gxm_profile_draws_ > 0) {
        gxm_profile_logged_ = true;
        const double inv_d = 1e6 / double(gxm_profile_draws_);
        const double inv_s = gxm_profile_scenes_ ? 1e6 / double(gxm_profile_scenes_) : 0.0;
        const double draw_total_ms =
            (gxm_t_patch_ + gxm_t_state_ + gxm_t_uniforms_ + gxm_t_textures_ + gxm_t_draw_) * 1000.0;
        RLOG("gxm-profile",
             "CPU submit: %llu draws (%.1f ms total, %.1f us/draw): patch %.1f ms (%.1f us), state %.1f ms (%.1f us), "
             "uniforms %.1f ms (%.1f us), textures %.1f ms (%.1f us), vstream+draw %.1f ms (%.1f us); "
             "%llu scenes: begin+end %.1f ms (%.1f us/scene)",
             (unsigned long long)gxm_profile_draws_, draw_total_ms, draw_total_ms * 1000.0 / double(gxm_profile_draws_),
             gxm_t_patch_ * 1000.0, gxm_t_patch_ * inv_d, gxm_t_state_ * 1000.0, gxm_t_state_ * inv_d,
             gxm_t_uniforms_ * 1000.0, gxm_t_uniforms_ * inv_d, gxm_t_textures_ * 1000.0, gxm_t_textures_ * inv_d,
             gxm_t_draw_ * 1000.0, gxm_t_draw_ * inv_d, (unsigned long long)gxm_profile_scenes_,
             gxm_t_scene_ * 1000.0, gxm_t_scene_ * inv_s);
        RLOG("gxm-profile",
             "uniform cache: skip %llu, reserve_pack %llu; "
             "registered params: direct_f32 %llu, direct_f16 %llu, fallback %llu",
             (unsigned long long)gxm_ub_skip_, (unsigned long long)gxm_ub_pack_,
             (unsigned long long)gxm_params_f32_, (unsigned long long)gxm_params_f16_,
             (unsigned long long)gxm_params_fallback_);
        const double win_s = gxm_scenes_win_ ? 1e6 / double(gxm_scenes_win_) : 0.0;
        RLOG("gxm-profile",
             "frames %d-%d: per draw, uniform bytes packed: vertex %.0f, fragment %.0f; set: vertex program %.2f, "
             "fragment program %.2f, textures %.2f, streams %.2f; draws taking <5 us %llu, <10 %llu, <20 %llu, "
             "<50 %llu, <100 %llu, >=100 %llu; %llu scenes: sceGxmBeginScene %.1f us, sceGxmEndScene %.1f us a scene "
             "(<50 us %llu, <100 %llu, <200 %llu, <500 %llu, >=500 %llu)",
             gpu_win_lo_, gpu_win_hi_, double(gxm_ub_bytes_[0]) * inv_d * 1e-6, double(gxm_ub_bytes_[1]) * inv_d * 1e-6,
             double(gxm_vp_sets_) * inv_d * 1e-6, double(gxm_fp_sets_) * inv_d * 1e-6,
             double(gxm_tex_sets_) * inv_d * 1e-6, double(gxm_stream_sets_) * inv_d * 1e-6,
             (unsigned long long)gxm_draw_hist_[0], (unsigned long long)gxm_draw_hist_[1],
             (unsigned long long)gxm_draw_hist_[2], (unsigned long long)gxm_draw_hist_[3],
             (unsigned long long)gxm_draw_hist_[4], (unsigned long long)gxm_draw_hist_[5],
             (unsigned long long)gxm_scenes_win_, gxm_t_begin_win_ * win_s, gxm_t_end_win_ * win_s,
             (unsigned long long)gxm_end_hist_[0], (unsigned long long)gxm_end_hist_[1],
             (unsigned long long)gxm_end_hist_[2], (unsigned long long)gxm_end_hist_[3],
             (unsigned long long)gxm_end_hist_[4]);
        if (gpu_profile_sync_ && gxm_sync_frames_ > 0) {
            RLOG("gxm-gpu-profile",
                 "hardware GPU scenes (%llu frames in [%d..%d]): avg sum_gpu %.3f ms/f, avg render_wall %.3f ms/f",
                 (unsigned long long)gxm_sync_frames_, gpu_win_lo_, gpu_win_hi_,
                 gxm_sync_gpu_sum_ms_ / double(gxm_sync_frames_), gxm_sync_tot_sum_ms_ / double(gxm_sync_frames_));
            std::vector<std::pair<std::string, SceneBucket>> sorted(gxm_scene_buckets_.begin(), gxm_scene_buckets_.end());
            std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
                return a.second.gpu_ms_sum > b.second.gpu_ms_sum;
            });
            for (const auto& [k, b] : sorted) {
                const double inv = 1.0 / double(b.count);
                const double per_f = 1.0 / double(gxm_sync_frames_);
                RLOG("gxm-gpu-profile",
                     "  %5.2f ms/f (%5.2f ms/sc, max %5.2f, sub %4.2f, tot %5.2f) x%-4llu | dr %5.1f tri %6.1f clr %.1f st %4.1f | %s",
                     b.gpu_ms_sum * per_f, b.gpu_ms_sum * inv, b.gpu_ms_max, b.sub_ms_sum * inv, b.tot_ms_sum * inv,
                     (unsigned long long)b.count, double(b.draws_sum) * inv, double(b.tris_sum) * inv,
                     double(b.clears_sum) * inv, double(b.stencil_draws_sum) * inv, k.c_str());
            }
        }
    }
}

gxm::MemoryStats GxmDevice::stats() const {
    gxm::MemoryStats s;
    if (heaps_[0]) s.cdram = heaps_[0]->stats();
    if (heaps_[1]) {
        std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
        s.lpddr = heaps_[1]->stats();
    }
    s.fixed = fixed_bytes_;
    s.buffers = buffer_bytes_ + transient_mem_.size;
    s.textures = texture_bytes_;
    s.lpddr_textures = lpddr_tex_bytes_;
    s.lpddr_textures_peak = lpddr_tex_peak_;
    s.lpddr_depth = lpddr_depth_bytes_;
    s.vertex_programs = vertex_programs_.size();
    s.fragment_programs = fragment_programs_.size();
    s.scenes = scenes_;
    s.draws = draws_;
    s.stencil_state_calls = stencil_state_calls_;
    s.kept_scenes = kept_scenes_;
    s.loaded_scenes = loaded_scenes_;
    s.dropped_scenes = dropped_scenes_;
    s.lost_tests = lost_tests_;
    s.clear_only_scenes = clear_only_scenes_;
    s.deferred_clears = deferred_clears_;
    s.deferred_drawn = deferred_drawn_;
    s.repeat_clears_skipped = repeat_clears_skipped_;
    s.replaced_clears = replaced_clears_;
    return s;
}

void GxmDevice::log_heap_layout(const char* when) const {
    auto dump = [&](const Heap* h, bool lock_lpddr) {
        if (!h) return;
        gxm::HeapStats st;
        std::vector<gxm::GxmHeap::BlockInfo> infos;
        if (lock_lpddr) {
            std::lock_guard<platform::Mutex> lk(g_lpddr_mu);
            st = h->stats();
            infos = h->block_infos();
        } else {
            st = h->stats();
            infos = h->block_infos();
        }
        std::string line;
        for (size_t i = 0; i < infos.size(); i++) {
            const auto& b = infos[i];
            char buf[96];
            std::snprintf(buf, sizeof buf, "%s#%u(%s %.1fM: used %.1fM, free %.1fM, max %.1fM, %u sp)",
                          i ? ", " : "", unsigned(i), b.own ? "own" : "shr", double(b.size) / 1048576.0,
                          double(b.size - b.free_bytes) / 1048576.0, double(b.free_bytes) / 1048576.0,
                          double(b.largest_free) / 1048576.0, unsigned(b.free_spans));
            line += buf;
        }
        RLOG("gxm", "%s %s blocks (%zu, used %.1f/%.1f MiB, peak %.1f MiB, %zu allocs): %s", when, h->name(),
             infos.size(), double(st.used) / 1048576.0, double(st.reserved) / 1048576.0,
             double(st.peak) / 1048576.0, st.allocations, line.empty() ? "none" : line.c_str());
    };
    const gxm::FreeMemory fm = gxm::free_memory();
    RLOG("gxm",
         "%s summary: lpddr_tex %.1f MiB (peak %.1f), lpddr_depth %.1f MiB, buffers %.1f MiB, retired %zu; "
         "free: heap_cdram %.1f, kern_cdram %.1f, for_tex %.1f, heap_lpddr %.1f, kern_user %.1f MiB",
         when, double(lpddr_tex_bytes_) / 1048576.0, double(lpddr_tex_peak_) / 1048576.0,
         double(lpddr_depth_bytes_) / 1048576.0,
         double(buffer_bytes_ + transient_mem_.size) / 1048576.0,
         retired_.size(), double(fm.heap_cdram) / 1048576.0, double(fm.kernel_cdram) / 1048576.0,
         double(fm.cdram_for_textures) / 1048576.0, double(fm.heap_lpddr) / 1048576.0,
         double(fm.kernel_user) / 1048576.0);
    dump(heaps_[0], false);
    dump(heaps_[1], true);
}

// Textures and buffers give their memory back through the device, once no draw reads it.
GxmTexture::~GxmTexture() {
    if (!g_device) return;
    g_device->forget(this);
    g_device->retire(mem, last_use);
}

GxmProgram::~GxmProgram() {
    if (g_device) g_device->release_program(this);
}

GxmBuffer::~GxmBuffer() {
    if (counted) {
        counters().buffers_live[int(kind)]--;
        counters().buffer_bytes_live[int(kind)] -= int64_t(size);
    }
    if (g_device) g_device->retire(mem, last_use);
}

}  // namespace

Device* device() { return gxm::boot_device(nullptr); }

Device* gxm::boot_device(void (*clear_failed)(Device*)) {
    if (g_device || g_tried) return g_device;
    g_tried = true;
    auto* d = new GxmDevice();
    if (!d->init(clear_failed)) {
        RERROR("gxm", "no GXM device");
        delete d;
        return nullptr;
    }
    g_device = d;
    return g_device;
}

void gxm::present_boot_frame(const uint32_t* pixels) {
    g_device->present_boot_frame(pixels);
}

Device* existing_device() { return g_device; }
void set_window_size(int, int) {}
void set_window_title(const char*) {}
const char* window_mode() { return "normal"; }
void* native_window() { return nullptr; }
void set_window_hook(WindowHook) {}

namespace gxm {

MemoryStats memory_stats() { return g_device ? g_device->stats() : MemoryStats(); }

void log_heap_layout(const char* when) {
    if (g_device) g_device->log_heap_layout(when);
}

void cap_cdram_blocks_for_tests(size_t bytes) { g_cdram_block_cap = bytes; }

void limit_cdram_for_tests(size_t free_bytes) {
    if (g_device) g_device->limit_cdram(free_bytes);
}

bool finish_for_tests() { return g_device && g_device->finish_for_tests(); }

void set_depth_memory_for_tests(bool cdram) {
    if (g_device) g_device->depth_heap_ = cdram ? 0 : 1;
}

void* context_for_tests() { return g_device ? g_device->context_for_tests() : nullptr; }

void forget_state_for_tests() {
    if (g_device) g_device->forget_state_for_tests();
}

void bound_programs_for_tests(const void*& vertex, const void*& fragment) {
    vertex = g_device ? g_device->bound_vertex_program_for_tests() : nullptr;
    fragment = g_device ? g_device->bound_fragment_program_for_tests() : nullptr;
}

const void* texture_for_tests(Texture* t) { return t ? &static_cast<GxmTexture*>(t)->tex : nullptr; }

FreeMemory free_memory() {
    FreeMemory f;
    if (g_device) {
        // reserved - used: own blocks are used whole, so this is what the shared blocks have free.
        const MemoryStats s = g_device->stats();
        f.heap_cdram = s.cdram.reserved - s.cdram.used;
        f.heap_lpddr = s.lpddr.reserved - s.lpddr.used;
    }
    SceKernelFreeMemorySizeInfo fm;
    std::memset(&fm, 0, sizeof fm);
    fm.size = sizeof fm;
    if (sceKernelGetFreeMemorySize(&fm) >= 0) {
        f.kernel_cdram = clamp_kernel_free_bytes(uint32_t(fm.size_cdram));
        f.kernel_user = clamp_kernel_free_bytes(uint32_t(fm.size_user));
    }
    f.cdram_for_textures = f.heap_cdram + f.kernel_cdram / kCdramBlock * kCdramBlock;
    return f;
}

size_t prewarm_cdram(size_t target_bytes) { return g_device ? g_device->prewarm_cdram(target_bytes) : 0; }
size_t prewarm_lpddr(size_t target_bytes) { return g_device ? g_device->prewarm_lpddr(target_bytes) : 0; }

size_t try_reclaim_empty_lpddr_for_oom() noexcept {
    if (g_gxm_lost.load(std::memory_order_acquire)) return 0;
    const SceUID owner = g_gxm_owner_tid.load(std::memory_order_acquire);
    if (owner < 0) return 0;
    if (sceKernelGetThreadId() != owner) {
        // Never invoke sceGxmUnmapMemory concurrently from a non-GXM thread; request immediate
        // empty-block trimming on the owner thread's next present().
        g_lpddr_reclaim_requested.store(true, std::memory_order_release);
        return 0;
    }

    constexpr size_t kBatch = 16;
    GxmHeap::DetachedBlock batch[kBatch];
    size_t total_freed = 0;
    for (;;) {
        size_t count = 0;
        {
            std::unique_lock<platform::Mutex> lk(g_lpddr_mu, std::try_to_lock);
            if (!lk.owns_lock() || !g_lpddr_heap || g_gxm_lost.load(std::memory_order_acquire)) break;
            count = g_lpddr_heap->detach_empty_shared(batch, kBatch);
            if (count == 0) break;
            size_t batch_bytes = 0;
            for (size_t i = 0; i < count; ++i) batch_bytes += batch[i].size;
            g_lpddr_heap->note_detached_free(batch_bytes);
        }
        // Unmap, return kernel USER_RW memblocks, and delete Block metadata strictly outside g_lpddr_mu
        // without allocating, taking the log lock, or touching non-atomic frame counters.
        for (size_t i = 0; i < count; ++i) {
            sceGxmUnmapMemory(batch[i].handle.base);
            sceKernelFreeMemBlock(SceUID(batch[i].handle.uid));
            total_freed += batch[i].size;
            GxmHeap::destroy_detached(batch[i]);
        }
        if (count < kBatch) break;
    }
    return total_freed;
}

void collect_retired_memory() {
    if (g_device) g_device->collect_retired_now();
}

FrameFigures take_frame_figures() {
    FrameFigures f;
    f.gpu_wait_seconds = g_frame_gpu_wait;
    f.blocks_made = g_blocks.made;
    f.blocks_released = g_blocks.released;
    f.block_seconds = g_blocks.seconds;
    f.clear_seconds = g_clear_seconds;
    g_frame_gpu_wait = 0;
    g_blocks = BlockFigures();
    g_blocks_ignored = BlockFigures();
    g_clear_seconds = 0;
    return f;
}

DisplayFigures take_display_figures() {
    DisplayFigures f;
    const uint32_t head = g_flip_head.load(std::memory_order_acquire);
    // A gap longer than the ring (no reader for 256 flips) keeps the newest entries.
    if (head - g_flip_tail > kFlipRing) {
        f.flips_lost = head - g_flip_tail - kFlipRing;
        g_flip_tail = head - kFlipRing;
    }
    static const double vblank_ms = [] {
        float hz = 0;
        return (sceDisplayGetRefreshRate(&hz) >= 0 && hz > 1.0f) ? 1000.0 / double(hz) : 1000.0 / 59.94;
    }();
    for (; g_flip_tail != head; g_flip_tail++) {
        const FlipRecord r = g_flip_ring[g_flip_tail % kFlipRing];
        f.flips++;
        if (r.interval == 0) continue;  // the run's first flip: nothing was shown before it
        f.vblanks += r.interval;
        if (r.interval > r.expected) f.missed_vblanks += r.interval - r.expected;
        f.max_interval_ms = std::max(f.max_interval_ms, double(r.interval) * vblank_ms);
    }
    return f;
}

double take_gpu_wait_seconds() {
    double w = g_gpu_wait;
    g_gpu_wait = 0;
    return w;
}

void set_common_dialog_active(bool active) { g_common_dialog_active = active; }

void pack_rgba4444(const uint8_t* rgba, size_t pixels, uint16_t* out) {
    for (size_t i = 0; i < pixels; i++, rgba += 4) {
        auto q = [](uint8_t v) { return uint16_t((v * 15 + 127) / 255); };
        out[i] = uint16_t(q(rgba[0]) | (q(rgba[1]) << 4) | (q(rgba[2]) << 8) | (q(rgba[3]) << 12));
    }
}

}  // namespace gxm

}  // namespace radical::gfx
