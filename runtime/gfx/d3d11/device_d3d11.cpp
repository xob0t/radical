// gfx::Device using D3D11 on Windows or DXVK-native on Linux (offscreen) and Switch (libnx NWindow).
//
// On Windows: one window, one flip-model swap chain (R8G8B8A8_UNORM, stretched into the client area when
// the window is resized), immediate context only. On Linux (DXVK-native): headless offscreen color + depth
// textures, backed by Vulkan (hardware or Mesa lavapipe); the only swap chain is a tiny hidden one presented once a
// frame so DXVK sees frame boundaries (create_frame_swap_chain), nothing is drawn into it. State objects, input
// layouts, samplers and constant buffers are cached by value; resources are plain D3D11 objects behind the gfx types.
#ifdef _WIN32
#include <windows.h>
#elif defined(__SWITCH__)
#include <strings.h>
#include <thread>
#define _stricmp strcasecmp
extern "C" {
struct NWindow;
NWindow* nwindowGetDefault();
bool appletMainLoop();
}
#else
#include <dlfcn.h>
#include <sched.h>
#include <strings.h>
#include <unistd.h>
#define _stricmp strcasecmp
#endif

#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <string>
#include <unordered_map>

#include "core/log.h"
#include "core/unity_math.h"

namespace {
inline void sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#elif defined(__SWITCH__)
    if (ms) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    else std::this_thread::yield();
#else
    if (ms == 0) sched_yield();
    else usleep(ms * 1000u);
#endif
}
}  // namespace
#include "gfx/d3d11/state_keys.h"
#include "gfx/device.h"
#include "gfx/instance_inputs.h"
#include "gfx/winding.h"
#include "gfx/gpu_cost.h"

namespace radical::gfx {

#if !defined(_WIN32) && !defined(__SWITCH__)
// DXVK's own presenter interfaces (dxvk src/dxgi/dxgi_interfaces.h; same IIDs and the same methods in the same
// order from v2.0 to master), which DXVK-native does not install. The D3D11 device makes a presenter from a surface
// factory without going through DXGI's swap chain: DXGI's Present reads the monitor's refresh rate, and on a display
// without one (Xvfb reports 0 Hz) it divides by zero (DxgiOutput::CacheMonitorData). Vulkan handles are pointers on
// 64-bit, so they are void* here. Declared outside the anonymous namespace: with internal linkage and no
// implementation in this file, GCC proves the only overrider of the interfaces DXVK implements is the pure
// virtual and turns the calls into __cxa_pure_virtual.
namespace dxvk_interop {

const GUID kIidDxvkSurfaceFactory = {0x1e7895a1, 0x1bc3, 0x4f9c, {0xa6, 0x70, 0x29, 0x0a, 0x4b, 0xc9, 0x58, 0x1a}};
const GUID kIidDxvkSwapChainFactory = {0xe7d6c3ca, 0x23a0, 0x4e08, {0x9f, 0x2f, 0xea, 0x52, 0x31, 0xdf, 0x66, 0x33}};
const GUID kIidUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

inline bool same_iid(REFIID a, const GUID& b) { return std::memcmp(&a, &b, sizeof b) == 0; }

struct IDxvkSurfaceFactory : public IUnknown {
    virtual int32_t STDMETHODCALLTYPE CreateSurface(void* instance, void* adapter, void** surface) = 0;
};

struct IDxvkSwapChain : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC1* desc) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAdapter(REFIID riid, void** out) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** out) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetImage(UINT buffer, REFIID riid, void** out) = 0;
    virtual UINT STDMETHODCALLTYPE GetImageIndex() = 0;
    virtual UINT STDMETHODCALLTYPE GetFrameLatency() = 0;
    virtual HANDLE STDMETHODCALLTYPE GetFrameLatencyEvent() = 0;
    virtual HRESULT STDMETHODCALLTYPE ChangeProperties(const DXGI_SWAP_CHAIN_DESC1* desc, const UINT* node_masks,
                                                       IUnknown* const* present_queues) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPresentRegion(const RECT* region) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetGammaControl(UINT count, const void* points) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetFrameLatency(UINT max_latency) = 0;
    virtual HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags,
                                              const DXGI_PRESENT_PARAMETERS* params) = 0;
    virtual UINT STDMETHODCALLTYPE CheckColorSpaceSupport(UINT space) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetColorSpace(UINT space) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetHDRMetaData(const void* metadata) = 0;
};

struct IDxvkSwapChainFactory : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateSwapChain(IDxvkSurfaceFactory* surfaces, const DXGI_SWAP_CHAIN_DESC1* desc,
                                                      IDxvkSwapChain** out) = 0;
};

// Makes the presenter's Vulkan surface on an SDL2 window (SDL_Vulkan_CreateSurface). DXVK holds a reference and
// asks again whenever it recreates the surface.
class SdlSurfaceFactory final : public IDxvkSurfaceFactory {
public:
    // SDL_Vulkan_CreateSurface: SDL_bool (SDL_Window*, VkInstance, VkSurfaceKHR*)
    using CreateSurfaceFn = int (*)(void* window, void* instance, void** surface);
    SdlSurfaceFactory(void* window, CreateSurfaceFn create) : window_(window), create_(create) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!same_iid(riid, kIidUnknown) && !same_iid(riid, kIidDxvkSurfaceFactory)) return E_NOINTERFACE;
        AddRef();
        *out = this;
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }
    int32_t STDMETHODCALLTYPE CreateSurface(void* instance, void* /*adapter*/, void** surface) override {
        constexpr int32_t kVkErrorInitializationFailed = -3;
        return create_(window_, instance, surface) ? 0 : kVkErrorInitializationFailed;
    }

private:
    void* window_;
    CreateSurfaceFn create_;
    std::atomic<ULONG> refs_{1};
};
}  // namespace dxvk_interop
#endif

namespace {

template <class T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// D3D11CreateDevice's flags. A deterministic run (RADICAL_FIXED_DT, player/timing.h) also keeps the driver from
// working on threads of its own. With them, the same frame, from the same draws with byte-identical inputs (buffers,
// constants, textures, the target's contents), came out one or two levels different in a few pixels depending on how
// the CPU and the GPU were paced: Rubinite's witch-first-run-win frame 4500, 8 pixels of the post-processing Uber
// pass, on an NVIDIA driver, whenever RADICAL_GPU_COST's queries or another GameAssembly build changed the pacing
// (most likely the driver swapping in a shader build it made in the background, which rounds differently). Without
// them it drew the same pixels under every pacing tried. Other runs keep the driver's default.
UINT device_flags() {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const char* e = std::getenv("RADICAL_FIXED_DT");
    if (e && *e && std::strcmp(e, "0") != 0) {
        flags |= D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
        RLOG("d3d11", "deterministic run (RADICAL_FIXED_DT): the driver makes no threads of its own");
    }
    return flags;
}

DXGI_FORMAT dxgi_format(Format f) {
    switch (f) {
        case Format::RGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case Format::RGBA8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case Format::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case Format::BGRA8_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case Format::R8: return DXGI_FORMAT_R8_UNORM;
        case Format::A8: return DXGI_FORMAT_A8_UNORM;
        case Format::RG8: return DXGI_FORMAT_R8G8_UNORM;
        case Format::R16F: return DXGI_FORMAT_R16_FLOAT;
        case Format::RG16F: return DXGI_FORMAT_R16G16_FLOAT;
        case Format::RGBA16_UNorm: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case Format::RGBA16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case Format::RG11B10F: return DXGI_FORMAT_R11G11B10_FLOAT;
        case Format::R32F: return DXGI_FORMAT_R32_FLOAT;
        case Format::RG32F: return DXGI_FORMAT_R32G32_FLOAT;
        case Format::RGBA32F: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case Format::D16: return DXGI_FORMAT_D16_UNORM;
        case Format::D24S8: return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case Format::D32F: return DXGI_FORMAT_D32_FLOAT;
        case Format::D32FS8: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        case Format::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Format::BC3: return DXGI_FORMAT_BC3_UNORM;
        case Format::BC4: return DXGI_FORMAT_BC4_UNORM;
        case Format::BC5: return DXGI_FORMAT_BC5_UNORM;
        case Format::BC7: return DXGI_FORMAT_BC7_UNORM;
        case Format::RGBA4: case Format::RGBX8: case Format::P4: case Format::P8: case Format::Unknown: break;  // RGBA4, RGBX8, P4, P8: sceGxm only
    }
    return DXGI_FORMAT_UNKNOWN;
}

DXGI_FORMAT attrib_dxgi(AttribFormat f, int dim) {
    static const DXGI_FORMAT f32[] = {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
    static const DXGI_FORMAT f16[] = {DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT};
    static const DXGI_FORMAT un8[] = {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM};
    static const DXGI_FORMAT sn8[] = {DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM};
    static const DXGI_FORMAT un16[] = {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM};
    static const DXGI_FORMAT sn16[] = {DXGI_FORMAT_R16_SNORM, DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_SNORM};
    static const DXGI_FORMAT u8[] = {DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_UINT};
    static const DXGI_FORMAT s8[] = {DXGI_FORMAT_R8_SINT, DXGI_FORMAT_R8G8_SINT, DXGI_FORMAT_R8G8B8A8_SINT, DXGI_FORMAT_R8G8B8A8_SINT};
    static const DXGI_FORMAT u16[] = {DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_UINT};
    static const DXGI_FORMAT s16[] = {DXGI_FORMAT_R16_SINT, DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R16G16B16A16_SINT};
    static const DXGI_FORMAT u32[] = {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32A32_UINT};
    static const DXGI_FORMAT s32[] = {DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32A32_SINT};
    int i = dim < 1 ? 0 : dim > 4 ? 3 : dim - 1;
    switch (f) {
        case AttribFormat::Float32: return f32[i];
        case AttribFormat::Float16: return f16[i];
        case AttribFormat::UNorm8: return un8[i];
        case AttribFormat::SNorm8: return sn8[i];
        case AttribFormat::UNorm16: return un16[i];
        case AttribFormat::SNorm16: return sn16[i];
        case AttribFormat::UInt8: return u8[i];
        case AttribFormat::SInt8: return s8[i];
        case AttribFormat::UInt16: return u16[i];
        case AttribFormat::SInt16: return s16[i];
        case AttribFormat::UInt32: return u32[i];
        case AttribFormat::SInt32: return s32[i];
    }
    return DXGI_FORMAT_R32G32B32A32_FLOAT;
}

const char* semantic_name(Semantic s) {
    switch (s) {
        case Semantic::Position: return "POSITION";
        case Semantic::Normal: return "NORMAL";
        case Semantic::Tangent: return "TANGENT";
        case Semantic::Color: return "COLOR";
        case Semantic::TexCoord: return "TEXCOORD";
        case Semantic::BlendWeight: return "BLENDWEIGHT";
        case Semantic::BlendIndices: return "BLENDINDICES";
        case Semantic::Other: break;
    }
    return "";
}

Semantic semantic_from(const char* name) {
    if (!_stricmp(name, "POSITION") || !_stricmp(name, "SV_POSITION")) return Semantic::Position;
    if (!_stricmp(name, "NORMAL")) return Semantic::Normal;
    if (!_stricmp(name, "TANGENT")) return Semantic::Tangent;
    if (!_stricmp(name, "COLOR")) return Semantic::Color;
    if (!_stricmp(name, "TEXCOORD")) return Semantic::TexCoord;
    if (!_stricmp(name, "BLENDWEIGHT") || !_stricmp(name, "BLENDWEIGHTS")) return Semantic::BlendWeight;
    if (!_stricmp(name, "BLENDINDICES")) return Semantic::BlendIndices;
    return Semantic::Other;
}

D3D11_BLEND blend_factor(uint8_t m, bool alpha) {
    switch (m) {
        case 0: return D3D11_BLEND_ZERO;
        case 1: return D3D11_BLEND_ONE;
        case 2: return alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
        case 3: return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
        case 4: return alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
        case 5: return D3D11_BLEND_SRC_ALPHA;
        case 6: return alpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
        case 7: return D3D11_BLEND_DEST_ALPHA;
        case 8: return D3D11_BLEND_INV_DEST_ALPHA;
        case 9: return D3D11_BLEND_SRC_ALPHA_SAT;
        case 10: return D3D11_BLEND_INV_SRC_ALPHA;
    }
    return D3D11_BLEND_ONE;
}

D3D11_BLEND_OP blend_op(uint8_t op) {
    switch (op) {
        case 1: return D3D11_BLEND_OP_SUBTRACT;
        case 2: return D3D11_BLEND_OP_REV_SUBTRACT;
        case 3: return D3D11_BLEND_OP_MIN;
        case 4: return D3D11_BLEND_OP_MAX;
    }
    return D3D11_BLEND_OP_ADD;
}

D3D11_COMPARISON_FUNC compare_func(uint8_t f) {
    switch (f) {
        case 1: return D3D11_COMPARISON_NEVER;
        case 2: return D3D11_COMPARISON_LESS;
        case 3: return D3D11_COMPARISON_EQUAL;
        case 4: return D3D11_COMPARISON_LESS_EQUAL;
        case 5: return D3D11_COMPARISON_GREATER;
        case 6: return D3D11_COMPARISON_NOT_EQUAL;
        case 7: return D3D11_COMPARISON_GREATER_EQUAL;
    }
    return D3D11_COMPARISON_ALWAYS;
}

D3D11_STENCIL_OP stencil_op(uint8_t op) {
    switch (op) {
        case 1: return D3D11_STENCIL_OP_ZERO;
        case 2: return D3D11_STENCIL_OP_REPLACE;
        case 3: return D3D11_STENCIL_OP_INCR_SAT;
        case 4: return D3D11_STENCIL_OP_DECR_SAT;
        case 5: return D3D11_STENCIL_OP_INVERT;
        case 6: return D3D11_STENCIL_OP_INCR;
        case 7: return D3D11_STENCIL_OP_DECR;
    }
    return D3D11_STENCIL_OP_KEEP;
}

D3D11_TEXTURE_ADDRESS_MODE address(Wrap w) {
    switch (w) {
        case Wrap::Repeat: return D3D11_TEXTURE_ADDRESS_WRAP;
        case Wrap::Clamp: return D3D11_TEXTURE_ADDRESS_CLAMP;
        case Wrap::Mirror: return D3D11_TEXTURE_ADDRESS_MIRROR;
        case Wrap::MirrorOnce: return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
    }
    return D3D11_TEXTURE_ADDRESS_WRAP;
}

// DXBC input signature (ISGN): the vertex attributes declared by a program (all_out, needed by
// ID3D11Device::CreateInputLayout) and the subset actually read (return value, ReadWriteMask != 0,
// matching Vita GXM's compiled attribute table), plus the generated system values it reads.
std::vector<ProgramInput> parse_isgn(const uint8_t* blob, size_t size, Stage stage, uint32_t& system_values,
                                     std::vector<ProgramInput>* all_out = nullptr) {
    std::vector<ProgramInput> out;
    if (all_out) all_out->clear();
    system_values = 0;
    if (size < 32 || std::memcmp(blob, "DXBC", 4) != 0) return out;
    uint32_t chunks = 0;
    std::memcpy(&chunks, blob + 28, 4);
    for (uint32_t c = 0; c < chunks && 32 + c * 4 + 4 <= size; c++) {
        uint32_t off = 0;
        std::memcpy(&off, blob + 32 + c * 4, 4);
        if (off + 8 > size) continue;
        if (std::memcmp(blob + off, "ISGN", 4) != 0) continue;
        const uint8_t* data = blob + off + 8;
        uint32_t chunk_size = 0, count = 0;
        std::memcpy(&chunk_size, blob + off + 4, 4);
        std::memcpy(&count, data, 4);
        for (uint32_t i = 0; i < count && 8 + (i + 1) * 24 <= chunk_size; i++) {
            const uint8_t* e = data + 8 + i * 24;
            uint32_t name_off, sem_index, sysval, comp_type, reg;
            std::memcpy(&name_off, e, 4);
            std::memcpy(&sem_index, e + 4, 4);
            std::memcpy(&sysval, e + 8, 4);
            std::memcpy(&comp_type, e + 12, 4);
            std::memcpy(&reg, e + 16, 4);
            uint8_t mask = e[20];
            uint8_t rw_mask = e[21];
            if (sysval != 0) {
                // D3D_NAME: 1 POSITION, 6 VERTEX_ID, 7 PRIMITIVE_ID, 8 INSTANCE_ID, 9 IS_FRONT_FACE,
                // 10 SAMPLE_INDEX; clip and cull distances are 2 and 3.
                switch (sysval) {
                    case 6: system_values |= kReadsVertexId; break;
                    case 7: system_values |= kReadsPrimitiveId; break;
                    case 8: system_values |= kReadsInstanceId; break;
                    case 1: case 2: case 3: case 9: case 10: break;
                    default: system_values |= kReadsOtherSystemValue;
                }
                continue;
            }
            if (stage != Stage::Vertex || name_off >= chunk_size) continue;
            ProgramInput in;
            in.semantic = semantic_from(reinterpret_cast<const char*>(data + name_off));
            in.index = uint8_t(sem_index);
            in.register_ = uint8_t(reg);
            int comps = 0;
            for (int b = 0; b < 4; b++)
                if (mask & (1 << b)) comps = b + 1;
            in.components = uint8_t(comps);
            if (in.semantic == Semantic::Other)
                RWARN("d3d11", "vertex input %s%u has no mesh channel", reinterpret_cast<const char*>(data + name_off), sem_index);
            if (all_out) all_out->push_back(in);
            // DXBC ISGN ReadWriteMask (byte 21) is 0 for declared vertex inputs that the
            // shader never reads (e.g. Shader Graph's unused NORMAL0/TANGENT0). CreateInputLayout
            // still requires the full ISGN (all_out), while Program::inputs reports only read
            // attributes to match Vita GXM and enable CPU-transform sprite batching.
            if (rw_mask != 0) out.push_back(in);
        }
    }
    return out;
}

bool is_sv_depth_name(const char* name, size_t max_len) {
    if (!std::memchr(name, 0, max_len)) return false;
    return !_stricmp(name, "SV_Depth") || !_stricmp(name, "SV_DepthGreaterEqual") ||
           !_stricmp(name, "SV_DepthLessEqual");
}

bool is_sv_coverage_name(const char* name, size_t max_len) {
    if (!std::memchr(name, 0, max_len)) return false;
    return !_stricmp(name, "SV_Coverage");
}

// DXBC output signature (OSGN / OSG5 / OSG1): reports whether a pixel shader outputs custom depth
// (SV_Depth*) or sample coverage mask (SV_Coverage, which can mask out samples like discard).
void parse_osgn_ps_outputs(const uint8_t* blob, size_t size, bool& writes_depth, bool& writes_coverage) {
    writes_depth = false;
    writes_coverage = false;
    if (!blob || size < 32 || std::memcmp(blob, "DXBC", 4) != 0) return;
    uint32_t chunks = 0;
    std::memcpy(&chunks, blob + 28, 4);
    for (uint32_t c = 0; c < chunks && 32 + c * 4 + 4 <= size; c++) {
        uint32_t off = 0;
        std::memcpy(&off, blob + 32 + c * 4, 4);
        if (off + 8 > size) continue;
        const bool is_osgn = std::memcmp(blob + off, "OSGN", 4) == 0;
        const bool is_osg5 = !is_osgn && std::memcmp(blob + off, "OSG5", 4) == 0;
        const bool is_osg1 = !is_osgn && !is_osg5 && std::memcmp(blob + off, "OSG1", 4) == 0;
        if (!is_osgn && !is_osg5 && !is_osg1) continue;
        const uint8_t* data = blob + off + 8;
        uint32_t chunk_size = 0, count = 0;
        std::memcpy(&chunk_size, blob + off + 4, 4);
        if (off + 8 + chunk_size > size || chunk_size < 8) continue;
        std::memcpy(&count, data, 4);
        const size_t elem_size = is_osg1 ? 32 : (is_osg5 ? 28 : 24);
        const size_t entry_off = (is_osg5 || is_osg1) ? 4 : 0;  // OSG5/OSG1 prepend a 4-byte stream index
        for (uint32_t i = 0; i < count && 8 + (i + 1) * elem_size <= chunk_size; i++) {
            const uint8_t* e = data + 8 + i * elem_size + entry_off;
            uint32_t name_off = 0, sysval = 0;
            std::memcpy(&name_off, e, 4);
            std::memcpy(&sysval, e + 8, 4);
            // D3D_NAME_DEPTH = 65, D3D_NAME_COVERAGE = 66, D3D_NAME_DEPTH_GREATER_EQUAL = 67,
            // D3D_NAME_DEPTH_LESS_EQUAL = 68.
            if (sysval == 65 || sysval == 67 || sysval == 68) writes_depth = true;
            if (sysval == 66) writes_coverage = true;
            if (name_off < chunk_size) {
                const char* nm = reinterpret_cast<const char*>(data + name_off);
                const size_t rem = chunk_size - name_off;
                if (is_sv_depth_name(nm, rem)) writes_depth = true;
                if (is_sv_coverage_name(nm, rem)) writes_coverage = true;
            }
        }
    }
}

// DXBC shader bytecode (SHDR / SHEX): true when a pixel shader contains a discard instruction
// (D3D10_SB_OPCODE_DISCARD = 13), or when bytecode is absent/malformed (conservative fallback).
bool parse_shex_may_discard(const uint8_t* blob, size_t size) {
    if (!blob || size < 32 || std::memcmp(blob, "DXBC", 4) != 0) return true;
    uint32_t chunks = 0;
    std::memcpy(&chunks, blob + 28, 4);
    for (uint32_t c = 0; c < chunks && 32 + c * 4 + 4 <= size; c++) {
        uint32_t off = 0;
        std::memcpy(&off, blob + 32 + c * 4, 4);
        if (off + 8 > size) continue;
        if (std::memcmp(blob + off, "SHDR", 4) != 0 && std::memcmp(blob + off, "SHEX", 4) != 0) continue;
        uint32_t chunk_size = 0;
        std::memcpy(&chunk_size, blob + off + 4, 4);
        if (off + 8 + chunk_size > size || chunk_size < 8 || (chunk_size % 4) != 0) return true;
        const uint8_t* data = blob + off + 8;
        const uint32_t word_count = chunk_size / 4;
        uint32_t num_tokens = 0;
        std::memcpy(&num_tokens, data + 4, 4);
        if (num_tokens < 2 || num_tokens > word_count) return true;
        constexpr uint32_t kDiscard = 13u;
        constexpr uint32_t kCustomData = 53u;
        uint32_t at = 2;
        while (at < num_tokens) {
            uint32_t tok = 0;
            std::memcpy(&tok, data + size_t(at) * 4, 4);
            const uint32_t op = tok & 0x7ffu;
            if (op == kDiscard) return true;
            uint32_t ilen = 0;
            if (op == kCustomData) {
                if (at + 1 >= num_tokens) return true;
                std::memcpy(&ilen, data + size_t(at + 1) * 4, 4);
            } else {
                ilen = (tok >> 24) & 0x7fu;
            }
            if (ilen == 0 || ilen > num_tokens - at) return true;
            at += ilen;
        }
        return false;
    }
    return true;
}

class D3D11Device;

std::atomic<uint64_t> g_next_res_id{1};

class D3DTexture : public Texture {
public:
    uint64_t id = g_next_res_id.fetch_add(1, std::memory_order_relaxed);
    ~D3DTexture() override;
    D3D11Device* owner = nullptr;
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11DepthStencilView* faces[6]{};
    bool ever_used = false;
    bool slow_for_tests = false;  // made while simulate_fast_memory_full was on, without fast_memory_only
};

class D3DBuffer : public Buffer {
public:
    uint64_t id = g_next_res_id.fetch_add(1, std::memory_order_relaxed);
    ~D3DBuffer() override {
        if (buf) {
            counters().buffers_live[int(kind)]--;
            counters().buffer_bytes_live[int(kind)] -= int64_t(size);
        }
        release(buf);
    }
    ID3D11Buffer* buf = nullptr;
};

class D3DProgram : public Program {
public:
    uint64_t id = g_next_res_id.fetch_add(1, std::memory_order_relaxed);
    ~D3DProgram() override {
        if (ps && gpu_cost::enabled()) gpu_cost::forget(this);
        release(vs);
        release(ps);
    }
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    std::vector<uint8_t> blob;  // vertex programs: kept for input layouts
    std::vector<ProgramInput> layout_inputs;  // full ISGN (including ReadWriteMask == 0) for CreateInputLayout
};

class D3D11Device : public Device {
public:
    bool init(int width, int height, const char* title);
    ~D3D11Device() override;

    std::unique_ptr<Texture> create_texture(const TextureDesc& desc, const void* data, size_t pitch) override;
    std::unique_ptr<Texture> create_cubemap(const TextureDesc& desc, const CubeReader& read) override;
    std::unique_ptr<Texture> create_volume(const TextureDesc& desc, int depth, const std::vector<uint8_t>& pixels) override;
    void update_texture(Texture* t, int mip, const void* data, size_t pitch) override;
    void generate_mips(Texture* t) override;
    std::unique_ptr<Buffer> create_buffer(BufferKind kind, size_t size, const void* data, BufferUsage usage) override;
    bool update_buffer(Buffer* b, const void* data, size_t size) override;
    uint8_t* map_ring_write(Buffer* buf, size_t offset, size_t size) override;
    void unmap_ring_write(Buffer* buf, size_t size) override;
    bool write_buffer(Buffer* b, size_t offset, const void* data, size_t size) override;
    uint64_t insert_fence() override;
    bool fence_done(uint64_t fence) override;
    bool wait_fence(uint64_t fence) override;
    uint64_t release_fence(Texture* t) override;
    bool texture_ever_used(const Texture* t) const override {
        return t && static_cast<const D3DTexture*>(t)->ever_used;
    }
    bool texture_in_fast_memory(const Texture* t) const override {
        return !t || !static_cast<const D3DTexture*>(t)->slow_for_tests;
    }
    bool texture_bound(const Texture* t) override;
    std::unique_ptr<Program> create_program(Stage stage, const void* blob, size_t size, const ProgramLayout* layout) override;

    std::unique_ptr<Texture> create_depth_cube(int side) override;
    void set_depth_face(Texture* depth, int face) override;
    void set_render_target(Texture* color, Texture* depth) override;
    Texture* backbuffer_depth() override { return &bb_depth_; }
    Texture* snapshot_depth(Texture*) override;
    void target_size(int& width, int& height) const override;
    void set_viewport(const Viewport& v) override;
    void set_scissor(const Viewport& v) override;
    void clear(bool color, const float rgba[4], bool depth, float z, bool stencil, uint8_t s) override;
    void set_constants(Stage stage, int slot, const void* data, size_t size) override;
    void set_constants_versioned(Stage stage, int slot, const void* data, size_t size,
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
        width = bb_width_;
        height = bb_height_;
    }
    void present(int vsync) override;
#if !defined(_WIN32) && !defined(__SWITCH__)
    double take_present_wait_seconds() override {
        double w = present_wait_;
        present_wait_ = 0;
        return w;
    }
#endif
    void resize(int width, int height) override;
    bool pump_events() override;
    bool read_pixels(Texture* t, int x, int y, int width, int height, std::vector<uint8_t>& rgba) override;
    // D3D11 makes a block-compressed texture only of whole 4x4 blocks at its top level.
    bool texture_supported(const TextureDesc& d) const override {
        if (dxgi_format(d.format) == DXGI_FORMAT_UNKNOWN) return false;
        return !is_block(d.format) || d.render_target || (d.width % 4 == 0 && d.height % 4 == 0);
    }
    void copy_texture(Texture* src, Texture* dst) override;
    bool copy_backbuffer(Texture* dst) override;
    bool grabs() const override { return !g_grabs_disabled_for_test; }
    bool hdr_targets() const override { return true; }
    bool gpu_profiling() const override { return gpu_profile_enabled_; }
    void gpu_frame_begin(int frame) override;
    void gpu_stage_begin(GpuStage stage) override;
    void gpu_stage_end(GpuStage stage) override;
    void gpu_frame_end() override;
    void gpu_collect_timings(std::vector<GpuFrameTiming>& out, bool flush) override;
    void gpu_cost_flush() override { cost_poll(true); }
    uint64_t gpu_ring_skipped() const override { return gpu_ring_skipped_; }
    void forget_texture(const D3DTexture* t);

    bool closed = false;
#ifdef _WIN32
    HWND hwnd = nullptr;
    std::string window_mode_ = "normal";
#else
    std::string window_mode_ = "hidden";
#endif

private:
    void bind_targets();
    bool create_backbuffer_views(int width, int height);
    void start_backbuffer_frame();
    ID3D11BlendState* blend_state(const BlendState& b);
    ID3D11RasterizerState* raster_state(const PipelineState& s);
    ID3D11DepthStencilState* depth_state(const PipelineState& s);
    ID3D11InputLayout* input_layout(D3DProgram* vs, const VertexAttrib* attribs, int count, uint16_t rates, int& default_slot);

    ID3D11Device* dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    ID3D11DeviceContext1* ctx1_ = nullptr;
#ifdef _WIN32
    IDXGISwapChain1* swap_ = nullptr;
#elif defined(__SWITCH__)
    IDXGISwapChain* swap_ = nullptr;
    bool present_failed_ = false;
#else
    // DXVK ends a frame only in a swap chain's Present (D3D11ImmediateContext::EndFrame). Until then a context keeps
    // every descriptor set it allocated and recycles none of them, so a run that only flushes grows its sets for
    // tens of thousands of draws (to about 2 x 49152 before DXVK submits the pool by size), and nothing keeps the CPU
    // from running any number of frames ahead of the GPU. On Mesa lavapipe each set is its own 4 KiB memfd mapping,
    // so a long run reached vm.max_map_count (65530), lavapipe's mmap failed and vkAllocateDescriptorSets wrote to
    // MAP_FAILED. A tiny hidden window's swap chain, presented once a frame, gives DXVK the frame boundary a game has:
    // sets are recycled each frame and the CPU stays within DXVK's frame latency of the GPU, as with a window on
    // Windows. Nothing is drawn into it. Null when SDL2 or the swap chain is unavailable: present() then only
    // flushes, as before.
    void create_frame_swap_chain();
    dxvk_interop::IDxvkSwapChain* frame_swap_ = nullptr;
    void* frame_window_ = nullptr;
    void (*sdl_destroy_window_)(void*) = nullptr;
    bool frame_swap_failed_ = false;
    double present_wait_ = 0;  // seconds the last present() spent in the frame swap chain's Present
#endif
    ID3D11RenderTargetView* bb_rtv_ = nullptr;
    ID3D11Texture2D* bb_tex_ = nullptr;
    D3DTexture bb_depth_;
    std::unique_ptr<D3DTexture> depth_copy_;
    int bb_width_ = 0, bb_height_ = 0;

    D3DTexture* color_ = nullptr;  // null: back buffer
    D3DTexture* depth_ = nullptr;
    uint64_t color_id_ = 0;
    uint64_t depth_id_ = 0;
    bool targets_dirty_ = true;
    Viewport viewport_;
    bool has_viewport_ = false;
    Viewport scissor_;
    bool has_scissor_ = false;

    std::unordered_map<uint64_t, ID3D11BlendState*> blend_states_;
    std::unordered_map<d3d11::RasterKey, ID3D11RasterizerState*, d3d11::RasterKeyHash> raster_states_;
    std::unordered_map<uint64_t, ID3D11DepthStencilState*> depth_states_;
    struct LayoutKey {
        uint64_t vs_id = 0;
        uint8_t n = 0;
        uint64_t hash = 0;
        uint64_t elems[32] = {};
        bool operator==(const LayoutKey& o) const {
            if (vs_id != o.vs_id || n != o.n || hash != o.hash) return false;
            return n == 0 || std::memcmp(elems, o.elems, size_t(n) * sizeof(uint64_t)) == 0;
        }
    };
    struct LayoutKeyHash {
        size_t operator()(const LayoutKey& k) const noexcept { return size_t(k.hash); }
    };
    std::unordered_map<LayoutKey, ID3D11InputLayout*, LayoutKeyHash> layouts_;
    std::unordered_map<uint32_t, ID3D11SamplerState*> samplers_;
    struct CB {
        ID3D11Buffer* buf = nullptr;
        size_t size = 0;        // allocated D3D11 buffer byte width (high-water mark)
        size_t valid_size = 0;  // 16-byte-aligned byte count valid in both buf and shadow
        std::vector<uint8_t> shadow;
        uint64_t content_ver = 0;
        bool bound = false;
    };
    CB constants_[int(Stage::Count)][16];
    ID3D11Buffer* defaults_ = nullptr;  // constant attributes (kDefaultVertexAttribs) for missing channels
    // Fences: event queries not yet seen done, oldest first, and the newest fence seen done.
    std::vector<std::pair<uint64_t, ID3D11Query*>> fences_;
    std::vector<ID3D11Query*> spare_queries_;
    uint64_t next_fence_ = 1, done_fence_ = 0;
    const Texture* bound_[2][16] = {};  // vertex, fragment: what set_texture bound per slot
    uint64_t bound_srv_id_[2][16] = {};
    ID3D11SamplerState* bound_sampler_[2][16] = {};
    uint32_t bound_sampler_key_[2][16] = {};
    bool bound_sampler_set_[2][16] = {};
    ID3D11InputLayout* cur_layout_ = nullptr;
    uint64_t last_layout_vs_id_ = 0;
    uint16_t last_layout_rates_ = 0;
    int last_layout_attrib_count_ = -1;
    int last_layout_default_slot_ = -1;
    ID3D11InputLayout* last_layout_ptr_ = nullptr;
    VertexAttrib last_layout_attribs_[16]{};
    D3D11_PRIMITIVE_TOPOLOGY cur_topo_ = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    uint64_t cur_vs_id_ = 0;
    uint64_t cur_ps_id_ = 0;
    bool ps_bound_ = false;
    ID3D11BlendState* cur_blend_ = nullptr;
    ID3D11BlendState* last_blend_ = nullptr;
    uint64_t last_blend_key_ = 0;
    bool last_blend_key_set_ = false;
    ID3D11DepthStencilState* cur_ds_ = nullptr;
    ID3D11DepthStencilState* last_ds_ = nullptr;
    uint64_t last_ds_key_ = 0;
    bool last_ds_key_set_ = false;
    UINT cur_stencil_ref_ = 0;
    ID3D11RasterizerState* cur_raster_ = nullptr;
    ID3D11RasterizerState* last_raster_ = nullptr;
    d3d11::RasterKey last_raster_key_{};
    bool last_raster_key_set_ = false;
    struct BoundVB {
        uint64_t id = 0;
        UINT stride = 0;
        UINT offset = 0;
        bool set = false;
    };
    BoundVB cur_vb_[16];
    uint64_t cur_ib_id_ = 0;
    DXGI_FORMAT cur_ib_fmt_ = DXGI_FORMAT_UNKNOWN;
    bool fence_failed_ = false;

    // Opt-in D3D11 timestamp query ring (RADICAL_GPU_PROFILE=1).
    static constexpr size_t kGpuRingSize = 6;
    static constexpr size_t kGpuMaxSpans = 256;
    struct GpuSpan {
        GpuStage stage = GpuStage::Frame;
        size_t pool_idx = 0;
        bool closed = false;
    };
    struct GpuFrameSlot {
        ID3D11Query* disjoint = nullptr;
        ID3D11Query* frame_begin = nullptr;
        ID3D11Query* frame_end = nullptr;
        std::vector<std::pair<ID3D11Query*, ID3D11Query*>> span_pool;
        std::vector<GpuSpan> spans;
        std::vector<size_t> open_stack;
        int nested_depth = 0;
        int frame = -1;
        bool pending = false;
        Counters start_counters{};
        Counters end_counters{};
    };
    bool gpu_profile_enabled_ = false;
    bool gpu_frame_active_ = false;
    size_t gpu_write_idx_ = 0;
    size_t gpu_read_idx_ = 0;
    uint64_t gpu_ring_skipped_ = 0;
    GpuFrameSlot gpu_ring_[kGpuRingSize];

    // RADICAL_GPU_COST=1 (gfx/gpu_cost.h): an occlusion query around every draw, its samples passed read back once
    // the frame is done; clears and copies are counted by their area. (Pipeline-statistics queries, which count
    // pixel-shader invocations, made one shot in witch-first-run-win differ by a level in a few pixels now and then;
    // occlusion queries replay.)
    struct CostFrame {
        int frame = -1;
        std::vector<gpu_cost::Op> ops;
        std::vector<ID3D11Query*> queries;  // one per op; null for clears and copies
        int screen_w = 0, screen_h = 0;
    };
    bool cost_enabled_ = false;
    CostFrame cost_cur_;
    std::vector<CostFrame> cost_pending_;
    std::vector<ID3D11Query*> cost_free_;
    void cost_op(gpu_cost::OpKind kind, const DrawCall* c, uint64_t pixels, ID3D11Query* q);
    void cost_poll(bool wait);
};

D3D11Device* g_device = nullptr;

D3DTexture::~D3DTexture() {
    if (owner && owner == g_device) owner->forget_texture(this);
    release(srv);
    release(rtv);
    if (faces[0]) {
        for (auto& face : faces) release(face);
    } else {
        release(dsv);
    }
    release(tex);
}
bool g_tried = false;
int g_width = 960, g_height = 544;
std::string g_title = "Radical";
WindowHook g_hook = nullptr;

#ifdef _WIN32
LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    intptr_t result = 0;
    if (g_hook && g_hook(hwnd, msg, wp, lp, &result)) return result;
    switch (msg) {
        case WM_CLOSE:
            if (g_device) g_device->closed = true;
            return 0;
        case WM_ERASEBKGND:
            return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), &w[0], n);
    return w;
}
#endif

bool D3D11Device::init(int width, int height, const char* title) {
#ifdef __SWITCH__
    (void)title;
    window_mode_ = window_mode();
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferDesc.Width = UINT(width);
    sd.BufferDesc.Height = UINT(height);
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.OutputWindow = nwindowGetDefault();
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, device_flags(), nullptr, 0,
                                                D3D11_SDK_VERSION, &sd, &swap_, &dev_, &got, &ctx_);
    if (FAILED(hr)) {
        RERROR("d3d11", "D3D11CreateDeviceAndSwapChain (NVK) failed: 0x%08x", unsigned(hr));
        return false;
    }
    ctx_->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1_));
    RLOG("d3d11", "DXVK-native (NVK), feature level %x", unsigned(got));
#elif defined(_WIN32)
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"RadicalWindow";
    RegisterClassExW(&wc);
    // RADICAL_WINDOW picks how the window appears:
    //   normal      shown and activated (the default, for a person playing)
    //   noactivate  shown behind other windows without taking focus
    //   hidden      never shown; rendering, present and readback still work (for agents and tests)
    std::string mode = window_mode();
    window_mode_ = mode;
    DWORD style = WS_OVERLAPPEDWINDOW;
    DWORD ex_style = mode == "noactivate" ? DWORD(WS_EX_NOACTIVATE) : 0;
    RECT r = {0, 0, width, height};
    AdjustWindowRect(&r, style, FALSE);
    hwnd = CreateWindowExW(ex_style, wc.lpszClassName, widen(title).c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        RERROR("d3d11", "CreateWindow failed: %lu", GetLastError());
        return false;
    }

    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got;
    const UINT flags = device_flags();
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 3, D3D11_SDK_VERSION, &dev_,
                                   &got, &ctx_);
    if (FAILED(hr)) {
        RWARN("d3d11", "hardware device failed (0x%08lx), trying WARP", hr);
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, 3, D3D11_SDK_VERSION, &dev_, &got, &ctx_);
    }
    if (FAILED(hr)) {
        RERROR("d3d11", "D3D11CreateDevice failed: 0x%08lx", hr);
        return false;
    }
    ctx_->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1_));

    IDXGIDevice* dxgi_dev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    dev_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev));
    if (dxgi_dev) dxgi_dev->GetAdapter(&adapter);
    if (adapter) adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
    if (adapter) {
        DXGI_ADAPTER_DESC ad;
        if (SUCCEEDED(adapter->GetDesc(&ad))) {
            char name[256];
            WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof name, nullptr, nullptr);
            RLOG("d3d11", "adapter %s, feature level %x", name, unsigned(got));
        }
    }
    if (!factory) {
        RERROR("d3d11", "no IDXGIFactory2");
        return false;
    }
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = UINT(width);
    sd.Height = UINT(height);
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    hr = factory->CreateSwapChainForHwnd(dev_, hwnd, &sd, nullptr, nullptr, &swap_);
    if (FAILED(hr)) {
        RWARN("d3d11", "flip-model swap chain failed (0x%08lx), using a blt-model one", hr);
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        sd.BufferCount = 1;
        hr = factory->CreateSwapChainForHwnd(dev_, hwnd, &sd, nullptr, nullptr, &swap_);
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    release(factory);
    release(adapter);
    release(dxgi_dev);
    if (FAILED(hr)) {
        RERROR("d3d11", "CreateSwapChainForHwnd failed: 0x%08lx", hr);
        return false;
    }
#else
    (void)title;
    window_mode_ = window_mode();
    // DXVK-native requires a WSI driver (default SDL2) and expects the host to have initialized SDL2 video
    // before D3D11CreateDevice queries Vulkan instance extensions. Load libSDL2 dynamically so Radical has
    // no build-time SDL2 dependency and fails cleanly instead of crashing if no display server is available.
    const char* wsi = std::getenv("DXVK_WSI_DRIVER");
    if (!wsi || !*wsi) {
        ::setenv("DXVK_WSI_DRIVER", "SDL2", 0);
        wsi = "SDL2";
    }
    if (std::strcmp(wsi, "SDL2") == 0) {
        constexpr uint32_t kSdlInitVideo = 0x00000020u;
        if (void* sdl = ::dlopen("libSDL2-2.0.so.0", RTLD_LAZY | RTLD_GLOBAL)) {
            using WasInitFn = uint32_t (*)(uint32_t);
            using InitFn = int (*)(uint32_t);
            using GetErrorFn = const char* (*)();
            auto was_init = reinterpret_cast<WasInitFn>(::dlsym(sdl, "SDL_WasInit"));
            auto init_fn = reinterpret_cast<InitFn>(::dlsym(sdl, "SDL_Init"));
            auto get_err = reinterpret_cast<GetErrorFn>(::dlsym(sdl, "SDL_GetError"));
            if (init_fn && (!was_init || (was_init(kSdlInitVideo) & kSdlInitVideo) == 0)) {
                if (init_fn(kSdlInitVideo) != 0) {
                    RERROR("d3d11", "SDL_Init(SDL_INIT_VIDEO) failed for DXVK-native: %s (for headless Linux without a display, run under xvfb-run)",
                           get_err ? get_err() : "unknown error");
                    return false;
                }
            }
        } else {
            RERROR("d3d11", "DXVK_WSI_DRIVER=SDL2 but libSDL2-2.0.so.0 could not be loaded: %s", ::dlerror());
            return false;
        }
    }
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    const UINT flags = device_flags();
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 3, D3D11_SDK_VERSION, &dev_,
                                   &got, &ctx_);
    if (FAILED(hr)) {
        RERROR("d3d11", "D3D11CreateDevice (DXVK-native) failed: 0x%08x", static_cast<unsigned int>(hr));
        return false;
    }
    ctx_->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1_));
    IDXGIDevice* dxgi_dev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    dev_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev));
    if (dxgi_dev) dxgi_dev->GetAdapter(&adapter);
    if (adapter) {
        DXGI_ADAPTER_DESC ad = {};
        if (SUCCEEDED(adapter->GetDesc(&ad))) {
            std::string name;
            for (size_t i = 0; i < 128 && ad.Description[i]; ++i) {
                const uint32_t ch = static_cast<uint32_t>(ad.Description[i]);
                name.push_back(ch < 128 ? char(ch) : '?');
            }
            RLOG("d3d11", "adapter %s (DXVK-native headless), feature level %x", name.c_str(), unsigned(got));
        }
    }
    release(adapter);
    release(dxgi_dev);
    create_frame_swap_chain();
#endif
    if (!create_backbuffer_views(width, height)) return false;

    // Constant vertex attributes for channels a mesh lacks (zeros, white, default normal, default tangent).
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof kDefaultVertexAttribs;
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA init = {kDefaultVertexAttribs, 0, 0};
    dev_->CreateBuffer(&bd, &init, &defaults_);

#ifdef _WIN32
    if (window_mode_ == "normal") {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        UpdateWindow(hwnd);
    } else if (window_mode_ == "noactivate") {
        SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
#endif
    viewport_ = {0, 0, width, height};
    if (const char* gp = std::getenv("RADICAL_GPU_PROFILE"); gp && std::strcmp(gp, "1") == 0) {
        bool ok = true;
        D3D11_QUERY_DESC dd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC td = {D3D11_QUERY_TIMESTAMP, 0};
        for (size_t i = 0; i < kGpuRingSize && ok; i++) {
            ok = SUCCEEDED(dev_->CreateQuery(&dd, &gpu_ring_[i].disjoint)) &&
                 SUCCEEDED(dev_->CreateQuery(&td, &gpu_ring_[i].frame_begin)) &&
                 SUCCEEDED(dev_->CreateQuery(&td, &gpu_ring_[i].frame_end));
        }
        gpu_profile_enabled_ = ok;
        if (ok) RLOG("d3d11", "GPU timestamp profiling on (RADICAL_GPU_PROFILE=1)");
        else RWARN("d3d11", "RADICAL_GPU_PROFILE=1 requested but timestamp query creation failed");
    }
    cost_enabled_ = gpu_cost::enabled();
    RLOG("d3d11", "window %dx%d (%s)", width, height, window_mode_.c_str());
    return true;
}

#if !defined(_WIN32) && !defined(__SWITCH__)
void D3D11Device::create_frame_swap_chain() {
    // DXVK-native's SDL2 WSI is the default; with another WSI driver present() keeps flushing only.
    const char* wsi = std::getenv("DXVK_WSI_DRIVER");
    if (!wsi || std::strcmp(wsi, "SDL2") != 0) {
        RWARN("d3d11", "DXVK_WSI_DRIVER=%s: no frame swap chain, so DXVK never ends a frame (descriptor sets grow)",
              wsi ? wsi : "");
        return;
    }
    void* sdl = ::dlopen("libSDL2-2.0.so.0", RTLD_LAZY | RTLD_GLOBAL | RTLD_NOLOAD);
    if (!sdl) return;
    using CreateWindowFn = void* (*)(const char*, int, int, int, int, uint32_t);
    using GetErrorFn = const char* (*)();
    auto create_window = reinterpret_cast<CreateWindowFn>(::dlsym(sdl, "SDL_CreateWindow"));
    auto create_surface = reinterpret_cast<dxvk_interop::SdlSurfaceFactory::CreateSurfaceFn>(
        ::dlsym(sdl, "SDL_Vulkan_CreateSurface"));
    auto get_err = reinterpret_cast<GetErrorFn>(::dlsym(sdl, "SDL_GetError"));
    sdl_destroy_window_ = reinterpret_cast<void (*)(void*)>(::dlsym(sdl, "SDL_DestroyWindow"));
    if (!create_window || !create_surface || !sdl_destroy_window_) return;
    constexpr uint32_t kSdlWindowHidden = 0x00000008u, kSdlWindowVulkan = 0x10000000u;
    constexpr int kSdlPosUndefined = 0x1FFF0000;
    constexpr int kSize = 16;
    frame_window_ = create_window("Radical", kSdlPosUndefined, kSdlPosUndefined, kSize, kSize,
                                  kSdlWindowHidden | kSdlWindowVulkan);
    if (!frame_window_) {
        RWARN("d3d11", "SDL_CreateWindow for the frame swap chain failed: %s; DXVK never ends a frame",
              get_err ? get_err() : "unknown error");
        return;
    }
    dxvk_interop::IDxvkSwapChainFactory* factory = nullptr;
    HRESULT hr = dev_->QueryInterface(dxvk_interop::kIidDxvkSwapChainFactory, reinterpret_cast<void**>(&factory));
    if (SUCCEEDED(hr) && factory) {
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = kSize;
        sd.Height = kSize;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        auto* surfaces = new dxvk_interop::SdlSurfaceFactory(frame_window_, create_surface);
        hr = factory->CreateSwapChain(surfaces, &sd, &frame_swap_);
        surfaces->Release();  // the swap chain keeps its own reference
    }
    release(factory);
    if (FAILED(hr) || !frame_swap_) {
        RWARN("d3d11", "frame swap chain failed (0x%08x); DXVK never ends a frame", static_cast<unsigned int>(hr));
        frame_swap_ = nullptr;
        sdl_destroy_window_(frame_window_);
        frame_window_ = nullptr;
        return;
    }
    // Sync interval 0: DXVK picks VK_PRESENT_MODE_IMMEDIATE_KHR, else MAILBOX, else FIFO (Presenter::pickPresentMode;
    // FIFO only when the surface offers neither), and logs the one it got ("Present mode:"). The present still waits
    // for DXVK's frame latency, i.e. for the GPU; take_present_wait_seconds keeps that out of the frame's work.
    RLOG("d3d11", "frame swap chain on a hidden %dx%d window (DXVK ends a frame at each present; sync interval 0, "
                  "so IMMEDIATE, else MAILBOX, else FIFO)", kSize, kSize);
}
#endif

D3D11Device::~D3D11Device() {
    if (g_device == this) g_device = nullptr;
    for (CostFrame& f : cost_pending_)
        for (ID3D11Query* q : f.queries) release(q);
    for (ID3D11Query* q : cost_cur_.queries) release(q);
    for (ID3D11Query* q : cost_free_) release(q);
    for (GpuFrameSlot& slot : gpu_ring_) {
        release(slot.disjoint);
        release(slot.frame_begin);
        release(slot.frame_end);
        for (auto& pair : slot.span_pool) {
            release(pair.first);
            release(pair.second);
        }
        slot.span_pool.clear();
    }
    for (auto& f : fences_) f.second->Release();
    for (ID3D11Query* q : spare_queries_) q->Release();
    for (auto& p : blend_states_) release(p.second);
    for (auto& p : raster_states_) release(p.second);
    for (auto& p : depth_states_) release(p.second);
    for (auto& p : layouts_) release(p.second);
    for (auto& p : samplers_) release(p.second);
    for (auto& stage : constants_)
        for (CB& cb : stage) release(cb.buf);
    release(defaults_);
    release(bb_rtv_);
    release(bb_tex_);
#if defined(_WIN32) || defined(__SWITCH__)
    release(swap_);
#else
    release(frame_swap_);
    if (frame_window_ && sdl_destroy_window_) sdl_destroy_window_(frame_window_);
    frame_window_ = nullptr;
#endif
    release(ctx1_);
    release(ctx_);
    release(dev_);
}

std::unique_ptr<Texture> D3D11Device::create_texture(const TextureDesc& desc, const void* data, size_t pitch) {
    // An injected failure is no memory: what the reclaim handler gives back is tried (gfx/device.h).
    while (take_injected_texture_failure())
        if (desc.no_reclaim || !reclaim_memory(texture_memory_for(desc))) return nullptr;
    // The probes' full fast memory (gfx/device.h): what the reclaim handler gives back doesn't help.
    if (fast_memory_full_simulated() && desc.fast_memory_only) {
        if (!desc.no_reclaim) reclaim_memory(texture_memory_for(desc));
        return nullptr;
    }
    auto t = std::make_unique<D3DTexture>();
    t->owner = this;
    t->desc = desc;
    t->slow_for_tests = fast_memory_full_simulated() && !desc.fast_memory_only;
    DXGI_FORMAT fmt = dxgi_format(desc.format);
    if (fmt == DXGI_FORMAT_UNKNOWN || desc.width <= 0 || desc.height <= 0) return nullptr;
    bool depth = is_depth(desc.format);
    bool block = is_block(desc.format);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = UINT(desc.width);
    td.Height = UINT(desc.height);
    td.MipLevels = UINT(desc.mips < 1 ? 1 : desc.mips);
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    if (depth) {
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        if (desc.sample_depth) {
            if (desc.format != Format::D32F) return nullptr;
            td.Format = DXGI_FORMAT_R32_TYPELESS;
            td.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        }
    } else {
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        // Mipped colour textures can render, so GenerateMips works on them (A8_UNORM is SRV-only on some adapters).
        const bool can_rt = !block && desc.format != Format::A8;
        if (desc.render_target || (can_rt && td.MipLevels > 1)) td.BindFlags |= D3D11_BIND_RENDER_TARGET;
        if (can_rt && td.MipLevels > 1) td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    }
    HRESULT hr = dev_->CreateTexture2D(&td, nullptr, &t->tex);
    while (hr == E_OUTOFMEMORY && !desc.no_reclaim && reclaim_memory(texture_memory_for(desc)))
        hr = dev_->CreateTexture2D(&td, nullptr, &t->tex);
    if (FAILED(hr)) {
        RERROR("d3d11", "CreateTexture2D %dx%d format %d failed: 0x%08x", desc.width, desc.height, int(desc.format),
               static_cast<unsigned int>(hr));
        return nullptr;
    }
    if (depth) {
        D3D11_DEPTH_STENCIL_VIEW_DESC ds{};
        ds.Format = fmt;
        ds.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        if (FAILED(dev_->CreateDepthStencilView(t->tex, desc.sample_depth ? &ds : nullptr, &t->dsv))) return nullptr;
        if (desc.sample_depth) {
            D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R32_FLOAT;
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            if (FAILED(dev_->CreateShaderResourceView(t->tex, &srv, &t->srv))) return nullptr;
        }
    } else {
        dev_->CreateShaderResourceView(t->tex, nullptr, &t->srv);
        if (td.BindFlags & D3D11_BIND_RENDER_TARGET) {
            D3D11_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = fmt;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            dev_->CreateRenderTargetView(t->tex, &rd, &t->rtv);
        }
    }
    // A new target starts cleared (colour 0; depth 0, reversed-Z far; stencil 0) rather than on whatever memory the
    // driver gave it: a game may blend into a RenderTexture, or sample it, before anything clears it, and its frames
    // would then depend on that memory, which differs from run to run (start_backbuffer_frame does the back buffer's).
    if (!data) {
        if (t->rtv && desc.render_target) {
            const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            ctx_->ClearRenderTargetView(t->rtv, zero);
        }
        if (t->dsv) {
            const bool stencil = desc.format == Format::D24S8 || desc.format == Format::D32FS8;
            ctx_->ClearDepthStencilView(t->dsv, D3D11_CLEAR_DEPTH | (stencil ? D3D11_CLEAR_STENCIL : 0u), 0.0f, 0);
        }
    }
    if (data) update_texture(t.get(), 0, data, pitch);
    return t;
}

std::unique_ptr<Texture> D3D11Device::create_cubemap(const TextureDesc& desc, const CubeReader& read) {
    if (desc.width <= 0 || desc.width != desc.height || desc.mips < 1 || desc.render_target ||
        is_depth(desc.format) || !texture_supported(desc)) return nullptr;

    auto t = std::make_unique<D3DTexture>();
    t->owner = this;
    t->desc = desc;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = UINT(desc.width);
    td.MipLevels = UINT(desc.mips);
    td.ArraySize = 6;
    td.Format = dxgi_format(desc.format);
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t->tex))) return nullptr;

    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = td.Format;
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
    view.TextureCube.MipLevels = td.MipLevels;
    if (FAILED(dev_->CreateShaderResourceView(t->tex, &view, &t->srv))) return nullptr;

    std::vector<uint8_t> pixels;
    for (int face = 0; face < 6; ++face) {
        for (int mip = 0; mip < desc.mips; ++mip) {
            const int side = std::max(1, desc.width >> mip);
            if (!read(face, mip, pixels) || pixels.size() != image_size(desc.format, side, side)) return nullptr;
            const UINT sub = D3D11CalcSubresource(mip, face, td.MipLevels);
            ctx_->UpdateSubresource(t->tex, sub, nullptr, pixels.data(), UINT(row_pitch(desc.format, side)), 0);
        }
    }
    return t;
}

std::unique_ptr<Texture> D3D11Device::create_volume(const TextureDesc& desc, int depth,
                                                   const std::vector<uint8_t>& pixels) {
    constexpr int limit = D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION;
    if (desc.width <= 0 || desc.height <= 0 || depth <= 0 || desc.width > limit || desc.height > limit ||
        depth > limit || desc.mips != 1 || desc.render_target || is_depth(desc.format) || is_block(desc.format) ||
        dxgi_format(desc.format) == DXGI_FORMAT_UNKNOWN) return nullptr;
    const size_t row = row_pitch(desc.format, desc.width);
    const size_t slice = row * desc.height;
    if (!row || uint64_t(slice) * depth != pixels.size()) return nullptr;

    D3D11_TEXTURE3D_DESC td{};
    td.Width = UINT(desc.width);
    td.Height = UINT(desc.height);
    td.Depth = UINT(depth);
    td.MipLevels = 1;
    td.Format = dxgi_format(desc.format);
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{pixels.data(), UINT(row), UINT(slice)};
    ID3D11Texture3D* volume = nullptr;
    auto t = std::make_unique<D3DTexture>();
    if (FAILED(dev_->CreateTexture3D(&td, &data, &volume))) return nullptr;
    // This texture is sample-only. The SRV owns the resource once creation succeeds.
    const HRESULT hr = dev_->CreateShaderResourceView(volume, nullptr, &t->srv);
    release(volume);
    if (FAILED(hr)) return nullptr;
    t->owner = this;
    t->desc = desc;
    return t;
}

void D3D11Device::update_texture(Texture* t, int mip, const void* data, size_t pitch) {
    auto* dt = static_cast<D3DTexture*>(t);
    if (!dt || !dt->tex || !data) return;
    int w = std::max(1, t->desc.width >> mip);
    if (!pitch) pitch = row_pitch(t->desc.format, w);
    ctx_->UpdateSubresource(dt->tex, UINT(mip), nullptr, data, UINT(pitch), 0);
}

void D3D11Device::generate_mips(Texture* t) {
    auto* dt = static_cast<D3DTexture*>(t);
    if (dt && dt->srv && t->desc.mips > 1 && dt->rtv) ctx_->GenerateMips(dt->srv);
}

std::unique_ptr<Buffer> D3D11Device::create_buffer(BufferKind kind, size_t size, const void* data, BufferUsage usage) {
    auto b = std::make_unique<D3DBuffer>();
    b->kind = kind;
    b->usage = usage;
    b->size = size;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = UINT((size + 15) & ~size_t(15));
    if (!bd.ByteWidth) bd.ByteWidth = 16;
    // Both kinds are D3D11 dynamic buffers. Dynamic ones are mapped with WRITE_DISCARD; static
    // ones take their partial writes with WRITE_NO_OVERWRITE, which BufferUsage's rule (no draw
    // in flight reads the range) makes safe and which never waits for the GPU. (UpdateSubresource
    // into a default-usage buffer the GPU is reading can stall or copy.)
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = kind == BufferKind::Vertex ? D3D11_BIND_VERTEX_BUFFER : D3D11_BIND_INDEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    HRESULT hr = dev_->CreateBuffer(&bd, nullptr, &b->buf);
    if (FAILED(hr)) {
        RERROR("d3d11", "CreateBuffer %zu failed: 0x%08x", size, static_cast<unsigned int>(hr));
        return nullptr;
    }
    b->size = bd.ByteWidth;
    counters().buffers_created++;
    counters().buffers_live[int(kind)]++;
    counters().buffer_bytes_live[int(kind)] += int64_t(b->size);
    if (usage == BufferUsage::Static) {
        // One discarding map first, so later no-overwrite maps have a buffer to write into.
        D3D11_MAPPED_SUBRESOURCE m;
        HRESULT mh = ctx_->Map(b->buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
        if (FAILED(mh)) {
            RERROR("d3d11", "Map of a new %zu-byte buffer failed: 0x%08x", size, static_cast<unsigned int>(mh));
            return nullptr;  // the destructor fixes the counters
        }
        std::memset(m.pData, 0, b->size);
        if (data) std::memcpy(m.pData, data, size);
        ctx_->Unmap(b->buf, 0);
    } else if (data && size) {
        if (!update_buffer(b.get(), data, size)) return nullptr;  // the destructor fixes the counters
    }
    return b;
}

bool D3D11Device::update_buffer(Buffer* b, const void* data, size_t size) {
    auto* db = static_cast<D3DBuffer*>(b);
    if (!db || !db->buf || !data || !size || size > b->size) return false;
    if (take_injected_buffer_update_failure()) return false;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(db->buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    std::memcpy(m.pData, data, size);
    ctx_->Unmap(db->buf, 0);
    counters().buffer_writes++;
    counters().buffer_write_bytes += size;
    return true;
}

uint8_t* D3D11Device::map_ring_write(Buffer* buf, size_t offset, size_t size) {
    auto* b = static_cast<D3DBuffer*>(buf);
    if (!b || !b->buf || b->usage != BufferUsage::Static || !size || offset >= b->size ||
        size > b->size - offset) return nullptr;
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(ctx_->Map(b->buf, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped))) return nullptr;
    return static_cast<uint8_t*>(mapped.pData) + offset;
}

void D3D11Device::unmap_ring_write(Buffer* buf, size_t size) {
    ctx_->Unmap(static_cast<D3DBuffer*>(buf)->buf, 0);
    counters().buffer_writes++;
    counters().buffer_write_bytes += size;
}

bool D3D11Device::write_buffer(Buffer* b, size_t offset, const void* data, size_t size) {
    auto* db = static_cast<D3DBuffer*>(b);
    if (!db || !db->buf || !data || !size || offset >= b->size || size > b->size - offset) return false;
    // A dynamic buffer streamed from offset 0 gets a fresh copy (earlier draws keep theirs).
    D3D11_MAP mode = b->usage == BufferUsage::Dynamic && offset == 0 ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE;
    D3D11_MAPPED_SUBRESOURCE m;
    HRESULT hr = ctx_->Map(db->buf, 0, mode, 0, &m);
    if (FAILED(hr)) {
        RERROR("d3d11", "Map of a %zu-byte buffer at %zu failed: 0x%08x", b->size, offset, static_cast<unsigned int>(hr));
        return false;
    }
    std::memcpy(static_cast<uint8_t*>(m.pData) + offset, data, size);
    ctx_->Unmap(db->buf, 0);
    counters().buffer_writes++;
    counters().buffer_write_bytes += size;
    return true;
}

uint64_t D3D11Device::insert_fence() {
    uint64_t n = next_fence_++;
    ID3D11Query* q = nullptr;
    if (!spare_queries_.empty()) {
        q = spare_queries_.back();
        spare_queries_.pop_back();
    } else {
        D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        if (FAILED(dev_->CreateQuery(&qd, &q))) q = nullptr;
    }
    if (!q) {
        // No query: this fence is never seen done, so what waits on it is never reused. Safe,
        // at the cost of memory.
        if (!fence_failed_) RERROR("d3d11", "CreateQuery(EVENT) failed: GPU fences never complete");
        fence_failed_ = true;
        return n;
    }
    ctx_->End(q);
    fences_.push_back({n, q});
    return n;
}

bool D3D11Device::fence_done(uint64_t fence) {
    if (fence <= done_fence_) return true;
    // Queries finish in order: take the done ones off the front.
    size_t k = 0;
    for (; k < fences_.size(); k++) {
        BOOL done = FALSE;
        if (ctx_->GetData(fences_[k].second, &done, sizeof done, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || !done) break;
        done_fence_ = fences_[k].first;
        spare_queries_.push_back(fences_[k].second);
    }
    fences_.erase(fences_.begin(), fences_.begin() + ptrdiff_t(k));
    return fence <= done_fence_;
}

uint64_t D3D11Device::release_fence(Texture* t) {
    // A bound SRV holds a reference: the texture would live on in its slot after it is destroyed.
    ID3D11ShaderResourceView* none = nullptr;
    for (int st = 0; st < 2; st++)
        for (int slot = 0; slot < 16; slot++)
            if (t && bound_[st][slot] == t) {
                if (st == 0) ctx_->VSSetShaderResources(UINT(slot), 1, &none);
                else ctx_->PSSetShaderResources(UINT(slot), 1, &none);
                bound_[st][slot] = nullptr;
                bound_srv_id_[st][slot] = 0;
            }
    return insert_fence();
}

bool D3D11Device::texture_bound(const Texture* t) {
    for (auto& stage : bound_)
        for (const Texture* b : stage)
            if (t && b == t) return true;
    return false;
}

bool D3D11Device::wait_fence(uint64_t fence) {
    if (fence_done(fence)) return true;
    ctx_->Flush();  // the queries reach the GPU
    const auto t0 = std::chrono::steady_clock::now();
    while (!fence_done(fence)) {
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(2)) return false;
        sleep_ms(0);
    }
    return true;
}

std::unique_ptr<Program> D3D11Device::create_program(Stage stage, const void* blob, size_t size, const ProgramLayout*) {
    auto p = std::make_unique<D3DProgram>();
    p->stage = stage;
    HRESULT hr;
    if (stage == Stage::Vertex) {
        hr = dev_->CreateVertexShader(blob, size, nullptr, &p->vs);
        p->blob.assign(static_cast<const uint8_t*>(blob), static_cast<const uint8_t*>(blob) + size);
        p->inputs = parse_isgn(static_cast<const uint8_t*>(blob), size, stage, p->system_values, &p->layout_inputs);
        p->may_discard = false;
    } else {
        hr = dev_->CreatePixelShader(blob, size, nullptr, &p->ps);
        parse_isgn(static_cast<const uint8_t*>(blob), size, stage, p->system_values);
        bool writes_depth = false;
        bool writes_coverage = false;
        parse_osgn_ps_outputs(static_cast<const uint8_t*>(blob), size, writes_depth, writes_coverage);
        p->writes_depth = writes_depth;
        p->may_discard = parse_shex_may_discard(static_cast<const uint8_t*>(blob), size) || writes_coverage;
    }
    if (FAILED(hr)) {
        RERROR("d3d11", "Create%sShader failed: 0x%08x", stage == Stage::Vertex ? "Vertex" : "Pixel",
               static_cast<unsigned int>(hr));
        return nullptr;
    }
    return p;
}

void D3D11Device::forget_texture(const D3DTexture* t) {
    if (!t) return;
    bool cleared_rt = false;
    if (color_ == t) {
        color_ = nullptr;
        color_id_ = 0;
        targets_dirty_ = true;
        cleared_rt = true;
    }
    if (depth_ == t) {
        depth_ = nullptr;
        depth_id_ = 0;
        targets_dirty_ = true;
        cleared_rt = true;
    }
    if (cleared_rt && ctx_) {
        ID3D11RenderTargetView* none_rtv = nullptr;
        ctx_->OMSetRenderTargets(0, &none_rtv, nullptr);
    }
    ID3D11ShaderResourceView* none = nullptr;
    for (int st = 0; st < 2; st++)
        for (int slot = 0; slot < 16; slot++)
            if (bound_[st][slot] == t || (t->id && bound_srv_id_[st][slot] == t->id)) {
                if (ctx_) {
                    if (st == 0) ctx_->VSSetShaderResources(UINT(slot), 1, &none);
                    else ctx_->PSSetShaderResources(UINT(slot), 1, &none);
                }
                bound_[st][slot] = nullptr;
                bound_srv_id_[st][slot] = 0;
            }
}

// Only create a typeless resource when a pass actually samples depth. Ordinary targets (including
// the swap chain depth attachment) keep their original formats, views and binding flags.
Texture* D3D11Device::snapshot_depth(Texture* depth) {
    if (!depth) return nullptr;
    const TextureDesc& d = depth->desc;
    if (!depth_copy_ || depth_copy_->desc.width != d.width || depth_copy_->desc.height != d.height ||
        depth_copy_->desc.format != d.format) {
        D3D11_TEXTURE2D_DESC td{};
        static_cast<D3DTexture*>(depth)->tex->GetDesc(&td);
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        switch (d.format) {
            case Format::D16: td.Format = DXGI_FORMAT_R16_TYPELESS; view.Format = DXGI_FORMAT_R16_UNORM; break;
            case Format::D24S8:
                td.Format = DXGI_FORMAT_R24G8_TYPELESS;
                view.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                break;
            case Format::D32F: td.Format = DXGI_FORMAT_R32_TYPELESS; view.Format = DXGI_FORMAT_R32_FLOAT; break;
            case Format::D32FS8:
                td.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
                view.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
                break;
            default: return nullptr;
        }
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        auto copy = std::make_unique<D3DTexture>();
        copy->owner = this;
        copy->desc = d;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &copy->tex)) ||
            FAILED(dev_->CreateShaderResourceView(copy->tex, &view, &copy->srv))) return nullptr;
        depth_copy_ = std::move(copy);
    }
    bind_targets();
    ctx_->CopyResource(depth_copy_->tex, static_cast<D3DTexture*>(depth)->tex);
    return depth_copy_.get();
}

std::unique_ptr<Texture> D3D11Device::create_depth_cube(int side) {
    if (side <= 0 || side > max_texture_side()) return nullptr;
    auto t = std::make_unique<D3DTexture>();
    t->owner = this;
    t->desc = {side, side, 1, Format::D32F, true};
    t->desc.sample_depth = t->desc.no_reclaim = true;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = UINT(side);
    td.MipLevels = td.SampleDesc.Count = 1;
    td.ArraySize = 6;
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t->tex))) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
    view.Format = DXGI_FORMAT_R32_FLOAT;
    view.TextureCube.MipLevels = 1;
    if (FAILED(dev_->CreateShaderResourceView(t->tex, &view, &t->srv))) return nullptr;
    D3D11_DEPTH_STENCIL_VIEW_DESC ds{};
    ds.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
    ds.Format = DXGI_FORMAT_D32_FLOAT;
    ds.Texture2DArray.ArraySize = 1;
    for (UINT i = 0; i < 6; ++i) {
        ds.Texture2DArray.FirstArraySlice = i;
        if (FAILED(dev_->CreateDepthStencilView(t->tex, &ds, &t->faces[i]))) return nullptr;
    }
    t->dsv = t->faces[0];
    return t;
}

void D3D11Device::set_depth_face(Texture* depth, int face) {
    auto* t = static_cast<D3DTexture*>(depth);
    if (!t || unsigned(face) >= 6 || !t->faces[face]) return;
    if (t->dsv != t->faces[face]) {
        t->dsv = t->faces[face];
        targets_dirty_ = true;
    }
    set_render_target(nullptr, t);
}

void D3D11Device::set_render_target(Texture* color, Texture* depth) {
    auto* c = static_cast<D3DTexture*>(color);
    auto* d = static_cast<D3DTexture*>(depth);
    if (c) c->ever_used = true;
    if (d) d->ever_used = true;
    const uint64_t cid = c ? c->id : 0;
    const uint64_t did = d ? d->id : 0;
    if (!targets_dirty_ && color_ == c && depth_ == d && color_id_ == cid && depth_id_ == did) return;
    color_ = c;
    depth_ = d;
    color_id_ = cid;
    depth_id_ = did;
    targets_dirty_ = true;
    // A texture can't be read and written at once: unbind only SRV slots holding the new target(s).
    if (c || d) {
        ID3D11ShaderResourceView* none = nullptr;
        for (int st = 0; st < 2; st++)
            for (int slot = 0; slot < 16; slot++) {
                const uint64_t bid = bound_srv_id_[st][slot];
                if (bid && (bid == cid || bid == did)) {
                    if (st == 0) ctx_->VSSetShaderResources(UINT(slot), 1, &none);
                    else ctx_->PSSetShaderResources(UINT(slot), 1, &none);
                    bound_[st][slot] = nullptr;
                    bound_srv_id_[st][slot] = 0;
                }
            }
    }
}

void D3D11Device::bind_targets() {
    if (!targets_dirty_) return;
    targets_dirty_ = false;
    counters().rt_switches++;
    if (!color_ && !depth_) {
        ctx_->OMSetRenderTargets(1, &bb_rtv_, bb_depth_.dsv);
        return;
    }
    ID3D11RenderTargetView* rtv = color_ ? color_->rtv : nullptr;
    ctx_->OMSetRenderTargets(rtv ? 1 : 0, rtv ? &rtv : nullptr, depth_ ? depth_->dsv : nullptr);
}

void D3D11Device::target_size(int& width, int& height) const {
    const Texture* t = color_ ? color_ : depth_;
    if (t) {
        width = t->desc.width;
        height = t->desc.height;
    } else {
        width = bb_width_;
        height = bb_height_;
    }
}

void D3D11Device::set_viewport(const Viewport& v) {
    if (has_viewport_ && viewport_.x == v.x && viewport_.y == v.y && viewport_.width == v.width &&
        viewport_.height == v.height)
        return;
    viewport_ = v;
    has_viewport_ = true;
    D3D11_VIEWPORT vp = {float(v.x), float(v.y), float(v.width), float(v.height), 0.0f, 1.0f};
    ctx_->RSSetViewports(1, &vp);
    counters().state_changes++;
}

void D3D11Device::set_scissor(const Viewport& v) {
    if (has_scissor_ && scissor_.x == v.x && scissor_.y == v.y && scissor_.width == v.width &&
        scissor_.height == v.height)
        return;
    scissor_ = v;
    has_scissor_ = true;
    D3D11_RECT r = {v.x, v.y, v.x + v.width, v.y + v.height};
    ctx_->RSSetScissorRects(1, &r);
    counters().state_changes++;
}

void D3D11Device::clear(bool color, const float rgba[4], bool depth, float z, bool stencil, uint8_t s) {
    bind_targets();
    if (color) {
        ID3D11RenderTargetView* rtv = (!color_ && !depth_) ? bb_rtv_ : color_ ? color_->rtv : nullptr;
        if (rtv) {
            int tw, th;
            target_size(tw, th);
            bool full = viewport_.x <= 0 && viewport_.y <= 0 && viewport_.x + viewport_.width >= tw &&
                        viewport_.y + viewport_.height >= th;
            if (!full && ctx1_) {
                D3D11_RECT r = {viewport_.x, viewport_.y, viewport_.x + viewport_.width, viewport_.y + viewport_.height};
                ctx1_->ClearView(rtv, rgba, &r, 1);
            } else {
                ctx_->ClearRenderTargetView(rtv, rgba);
            }
            if (cost_enabled_) {
                const int cw = full ? tw : std::max(0, std::min(viewport_.width, tw)),
                          ch = full ? th : std::max(0, std::min(viewport_.height, th));
                cost_op(gpu_cost::OpKind::Clear, nullptr, uint64_t(cw) * uint64_t(ch), nullptr);
            }
        }
    }
    if (depth || stencil) {
        ID3D11DepthStencilView* dsv = (!color_ && !depth_) ? bb_depth_.dsv : depth_ ? depth_->dsv : nullptr;
        if (dsv)
            ctx_->ClearDepthStencilView(dsv, (depth ? D3D11_CLEAR_DEPTH : 0) | (stencil ? D3D11_CLEAR_STENCIL : 0), z, s);
    }
}

void D3D11Device::set_constants(Stage stage, int slot, const void* data, size_t size) {
    set_constants_versioned(stage, slot, data, size, 0);
}

void D3D11Device::set_constants_versioned(Stage stage, int slot, const void* data, size_t size,
                                          uint64_t content_version) {
    if (slot < 0 || slot >= 16 || !size) return;
    CB& cb = constants_[int(stage)][slot];
    size_t want = (size + 15) & ~size_t(15);
    bool rebind = !cb.bound;
    if (!cb.buf || cb.size < want) {
        release(cb.buf);
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = UINT(want);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev_->CreateBuffer(&bd, nullptr, &cb.buf))) return;
        cb.size = want;
        cb.valid_size = 0;
        cb.content_ver = 0;
        cb.bound = false;
        rebind = true;
    }
    if (!rebind && content_version != 0 && cb.content_ver == content_version && cb.valid_size >= want) {
        return;
    }
    if (!rebind && cb.valid_size >= want && std::memcmp(cb.shadow.data(), data, size) == 0) {
        bool tail_zero = true;
        for (size_t i = size; i < want; i++) {
            if (cb.shadow[i] != 0) {
                tail_zero = false;
                break;
            }
        }
        if (tail_zero) {
            cb.content_ver = content_version;
            return;
        }
    }
    if (cb.shadow.size() < want) cb.shadow.resize(want);
    std::memcpy(cb.shadow.data(), data, size);
    if (want > size) std::memset(cb.shadow.data() + size, 0, want - size);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(cb.buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        cb.valid_size = 0;  // the buffer wasn't written: don't let the next identical write skip it
        cb.content_ver = 0;
        return;
    }
    std::memcpy(m.pData, cb.shadow.data(), want);
    ctx_->Unmap(cb.buf, 0);
    cb.valid_size = want;
    cb.content_ver = content_version;
    counters().cb_uploads++;
    if (rebind) {
        if (stage == Stage::Vertex) ctx_->VSSetConstantBuffers(UINT(slot), 1, &cb.buf);
        else ctx_->PSSetConstantBuffers(UINT(slot), 1, &cb.buf);
        cb.bound = true;
        counters().state_changes++;
    }
}

void D3D11Device::set_constants_borrowed_batch(const BorrowedCB* cbs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const BorrowedCB& c = cbs[i];
        if (c.slot < 0 || c.slot >= 16 || !c.size) continue;
        const CB& cb = constants_[int(c.stage)][c.slot];
        const size_t want = (c.size + 15) & ~size_t(15);
        if (cb.bound && c.version != 0 && cb.content_ver == c.version && cb.valid_size >= want) continue;
        set_constants_versioned(c.stage, c.slot, c.data, c.size, c.version);
    }
}

void D3D11Device::set_textures_and_samplers_batch(const BoundTexture* items, size_t count) {
    if (targets_dirty_ && count > 0) bind_targets();
    for (size_t i = 0; i < count; ++i) {
        const BoundTexture& it = items[i];
        const int st = it.stage == Stage::Vertex ? 0 : 1;
        if (it.tex_slot >= 0 && it.tex_slot < 16) {
            auto* dt = static_cast<D3DTexture*>(it.tex);
            if (dt) dt->ever_used = true;
            const uint64_t tid = dt ? dt->id : 0;
            if (bound_[st][it.tex_slot] != it.tex || bound_srv_id_[st][it.tex_slot] != tid) {
                ID3D11ShaderResourceView* srv = dt ? dt->srv : nullptr;
                if (st == 0) ctx_->VSSetShaderResources(UINT(it.tex_slot), 1, &srv);
                else ctx_->PSSetShaderResources(UINT(it.tex_slot), 1, &srv);
                counters().texture_binds++;
                const bool is_target = dt && (dt == color_ || dt == depth_);
                bound_[st][it.tex_slot] = is_target ? nullptr : it.tex;
                bound_srv_id_[st][it.tex_slot] = is_target ? 0 : tid;
            }
        }
        if (it.smp_slot >= 0 && it.smp_slot < 16) {
            const uint32_t key =
                uint32_t(it.sampler.filter) | uint32_t(it.sampler.wrap_u) << 4 | uint32_t(it.sampler.wrap_v) << 8 |
                uint32_t(it.sampler.aniso) << 12 | uint32_t(it.sampler.wrap_w) << 20;
            if (!bound_sampler_set_[st][it.smp_slot] || bound_sampler_key_[st][it.smp_slot] != key) {
                set_sampler(it.stage, it.smp_slot, it.sampler);
            }
        }
    }
}

void D3D11Device::set_texture_and_sampler(Stage stage, int tex_slot, Texture* t, int smp_slot, const Sampler& s) {
    const int st = stage == Stage::Vertex ? 0 : 1;
    if (tex_slot >= 0 && tex_slot < 16) {
        if (targets_dirty_) bind_targets();
        auto* dt = static_cast<D3DTexture*>(t);
        if (dt) dt->ever_used = true;
        const uint64_t tid = dt ? dt->id : 0;
        if (bound_[st][tex_slot] != t || bound_srv_id_[st][tex_slot] != tid) {
            ID3D11ShaderResourceView* srv = dt ? dt->srv : nullptr;
            if (st == 0) ctx_->VSSetShaderResources(UINT(tex_slot), 1, &srv);
            else ctx_->PSSetShaderResources(UINT(tex_slot), 1, &srv);
            counters().texture_binds++;
            const bool is_target = dt && (dt == color_ || dt == depth_);
            bound_[st][tex_slot] = is_target ? nullptr : t;
            bound_srv_id_[st][tex_slot] = is_target ? 0 : tid;
        }
    }
    if (smp_slot >= 0 && smp_slot < 16) {
        const uint32_t key =
            uint32_t(s.filter) | uint32_t(s.wrap_u) << 4 | uint32_t(s.wrap_v) << 8 | uint32_t(s.aniso) << 12 |
            uint32_t(s.wrap_w) << 20;
        if (!bound_sampler_set_[st][smp_slot] || bound_sampler_key_[st][smp_slot] != key) {
            set_sampler(stage, smp_slot, s);
        }
    }
}

void D3D11Device::set_texture(Stage stage, int slot, Texture* t) {
    if (slot < 0 || slot >= 16) return;
    // Commit any pending render-target switch before binding an SRV so a previous target
    // is unbound from OM before being bound for sampling (otherwise D3D11 nulls the SRV).
    if (targets_dirty_) bind_targets();
    const int st = stage == Stage::Vertex ? 0 : 1;
    auto* dt = static_cast<D3DTexture*>(t);
    if (dt) dt->ever_used = true;
    const uint64_t tid = dt ? dt->id : 0;
    if (bound_[st][slot] == t && bound_srv_id_[st][slot] == tid) return;
    ID3D11ShaderResourceView* srv = dt ? dt->srv : nullptr;
    if (stage == Stage::Vertex) ctx_->VSSetShaderResources(UINT(slot), 1, &srv);
    else ctx_->PSSetShaderResources(UINT(slot), 1, &srv);
    counters().texture_binds++;
    // D3D11 binds null instead of a texture that is the current render target. Record the slot as
    // empty then, so binding the same texture again after the target changes isn't skipped.
    const bool is_target = dt && (dt == color_ || dt == depth_);
    bound_[st][slot] = is_target ? nullptr : t;
    bound_srv_id_[st][slot] = is_target ? 0 : tid;
}

void D3D11Device::set_sampler(Stage stage, int slot, const Sampler& s) {
    if (slot < 0 || slot >= 16) return;
    const int st = stage == Stage::Vertex ? 0 : 1;
    const uint32_t key =
        uint32_t(s.filter) | uint32_t(s.wrap_u) << 4 | uint32_t(s.wrap_v) << 8 | uint32_t(s.aniso) << 12 |
        uint32_t(s.wrap_w) << 20;
    if (bound_sampler_set_[st][slot] && bound_sampler_key_[st][slot] == key) return;
    ID3D11SamplerState*& ss = samplers_[key];
    if (!ss) {
        D3D11_SAMPLER_DESC sd = {};
        bool aniso = s.aniso > 1 && s.filter != Filter::Point;
        sd.Filter = aniso ? D3D11_FILTER_ANISOTROPIC
                    : s.filter == Filter::Point    ? D3D11_FILTER_MIN_MAG_MIP_POINT
                    : s.filter == Filter::Bilinear ? D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT
                                                   : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = address(s.wrap_u);
        sd.AddressV = address(s.wrap_v);
        sd.AddressW = address(s.wrap_w);
        sd.MaxAnisotropy = aniso ? s.aniso : 1;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        if (s.filter == Filter::CompareBilinear) {
            // Unity shadow maps on this backend use reversed Z.
            sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
            sd.ComparisonFunc = D3D11_COMPARISON_GREATER_EQUAL;
        }
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        dev_->CreateSamplerState(&sd, &ss);
    }
    bound_sampler_key_[st][slot] = key;
    bound_sampler_set_[st][slot] = true;
    if (bound_sampler_[st][slot] == ss) return;
    bound_sampler_[st][slot] = ss;
    if (stage == Stage::Vertex) ctx_->VSSetSamplers(UINT(slot), 1, &ss);
    else ctx_->PSSetSamplers(UINT(slot), 1, &ss);
    counters().state_changes++;
}

ID3D11BlendState* D3D11Device::blend_state(const BlendState& b) {
    const uint64_t key = d3d11::blend_state_key(b);
    if (last_blend_key_set_ && last_blend_key_ == key) return last_blend_;
    ID3D11BlendState*& s = blend_states_[key];
    if (!s) {
        D3D11_BLEND_DESC bd = {};
        D3D11_RENDER_TARGET_BLEND_DESC& rt = bd.RenderTarget[0];
        rt.BlendEnable = b.enabled();
        rt.SrcBlend = blend_factor(b.src, false);
        rt.DestBlend = blend_factor(b.dst, false);
        rt.BlendOp = blend_op(b.op);
        rt.SrcBlendAlpha = blend_factor(b.src_alpha, true);
        rt.DestBlendAlpha = blend_factor(b.dst_alpha, true);
        rt.BlendOpAlpha = blend_op(b.op_alpha);
        // ShaderLab's ColorWriteMask is A=1 B=2 G=4 R=8; D3D's is R=1 G=2 B=4 A=8.
        uint8_t m = 0;
        if (b.write_mask & 8) m |= D3D11_COLOR_WRITE_ENABLE_RED;
        if (b.write_mask & 4) m |= D3D11_COLOR_WRITE_ENABLE_GREEN;
        if (b.write_mask & 2) m |= D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (b.write_mask & 1) m |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
        rt.RenderTargetWriteMask = m;
        dev_->CreateBlendState(&bd, &s);
    }
    last_blend_ = s;
    last_blend_key_ = key;
    last_blend_key_set_ = true;
    return s;
}

ID3D11RasterizerState* D3D11Device::raster_state(const PipelineState& st) {
    d3d11::RasterKey key = d3d11::RasterKey::from(st);
    key.front_ccw = effective_front_ccw(key.front_ccw);
    if (last_raster_key_set_ && last_raster_key_ == key) return last_raster_;
    ID3D11RasterizerState*& s = raster_states_[key];
    if (!s) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = key.cull == 0 ? D3D11_CULL_NONE : key.cull == 1 ? D3D11_CULL_FRONT : D3D11_CULL_BACK;
        rd.FrontCounterClockwise = key.front_ccw;
        rd.DepthBias = key.depth_bias;
        rd.SlopeScaledDepthBias = key.slope_bias();
        rd.DepthClipEnable = key.depth_clip;
        rd.ScissorEnable = key.scissor;
        dev_->CreateRasterizerState(&rd, &s);
    }
    last_raster_ = s;
    last_raster_key_ = key;
    last_raster_key_set_ = true;
    return s;
}

ID3D11DepthStencilState* D3D11Device::depth_state(const PipelineState& st) {
    const uint64_t key = d3d11::depth_state_key(st);
    if (last_ds_key_set_ && last_ds_key_ == key) return last_ds_;
    ID3D11DepthStencilState*& s = depth_states_[key];
    if (!s) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = st.ztest != 0 && !(st.ztest == 8 && !st.zwrite);
        dd.DepthWriteMask = st.zwrite ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = compare_func(st.ztest);
        dd.StencilEnable = st.stencil.enabled ? TRUE : FALSE;
        if (st.stencil.enabled) {
            dd.StencilReadMask = st.stencil.read_mask;
            dd.StencilWriteMask = st.stencil.write_mask;
            dd.FrontFace.StencilFunc = compare_func(st.stencil.front.comp);
            dd.FrontFace.StencilPassOp = stencil_op(st.stencil.front.pass);
            dd.FrontFace.StencilFailOp = stencil_op(st.stencil.front.fail);
            dd.FrontFace.StencilDepthFailOp = stencil_op(st.stencil.front.zfail);
            dd.BackFace.StencilFunc = compare_func(st.stencil.back.comp);
            dd.BackFace.StencilPassOp = stencil_op(st.stencil.back.pass);
            dd.BackFace.StencilFailOp = stencil_op(st.stencil.back.fail);
            dd.BackFace.StencilDepthFailOp = stencil_op(st.stencil.back.zfail);
        }
        dev_->CreateDepthStencilState(&dd, &s);
    }
    last_ds_ = s;
    last_ds_key_ = key;
    last_ds_key_set_ = true;
    return s;
}

ID3D11InputLayout* D3D11Device::input_layout(D3DProgram* vs, const VertexAttrib* attribs, int count, uint16_t rates, int& default_slot) {
    if (count >= 0 && count <= 16 && vs->id == last_layout_vs_id_ && count == last_layout_attrib_count_ &&
        last_layout_ptr_ && rates == last_layout_rates_ &&
        (count == 0 || std::memcmp(attribs, last_layout_attribs_, size_t(count) * sizeof(VertexAttrib)) == 0)) {
        default_slot = last_layout_default_slot_;
        return last_layout_ptr_;
    }
    // The key: the program's unique id (which fixes semantic names/indices) and the resolved (format, slot, offset) per input.
    LayoutKey key;
    key.vs_id = vs->id;
    uint64_t h = 14695981039346656037ull ^ (vs->id * 1099511628211ull);
    int n = 0;
    default_slot = -1;
    for (const ProgramInput& in : vs->layout_inputs) {
        if (n >= 32) break;
        const VertexAttrib* a = nullptr;
        for (int i = 0; i < count; i++)
            if (attribs[i].semantic == in.semantic && (in.semantic != Semantic::TexCoord || attribs[i].index == in.index)) {
                a = &attribs[i];
                break;
            }
        DXGI_FORMAT fmt;
        UINT slot;
        UINT offset;
        if (a) {
            fmt = attrib_dxgi(a->format, a->dim);
            slot = a->stream;
            offset = a->offset;
        } else {
            default_slot = 15;
            fmt = DXGI_FORMAT_R32G32B32A32_FLOAT;
            slot = 15;
            offset = default_vertex_attrib_offset(*vs, in.semantic, in.index);
        }
        const bool per_instance = slot < 15 && (rates & (1u << slot));
        const uint64_t packed = uint64_t(uint32_t(fmt)) | (uint64_t(slot & 0xffu) << 16) |
                                (uint64_t(offset) << 24) | (uint64_t(per_instance) << 63);
        key.elems[n++] = packed;
        h = (h ^ packed) * 1099511628211ull;
    }
    key.n = uint8_t(n);
    key.hash = h ^ uint64_t(n);
    ID3D11InputLayout*& layout = layouts_[key];
    if (!layout) {
        D3D11_INPUT_ELEMENT_DESC elems[32];
        int ei = 0;
        for (const ProgramInput& in : vs->layout_inputs) {
            if (ei >= n) break;
            const uint64_t packed = key.elems[ei];
            D3D11_INPUT_ELEMENT_DESC& e = elems[ei++];
            e.SemanticName = semantic_name(in.semantic);
            if (!*e.SemanticName) e.SemanticName = "TEXCOORD";
            e.SemanticIndex = in.index;
            e.InstanceDataStepRate = UINT(packed >> 63);
            e.InputSlotClass = e.InstanceDataStepRate ? D3D11_INPUT_PER_INSTANCE_DATA : D3D11_INPUT_PER_VERTEX_DATA;
            e.Format = DXGI_FORMAT(packed & 0xffffu);
            e.InputSlot = UINT((packed >> 16) & 0xffu);
            e.AlignedByteOffset = UINT(packed >> 24);
        }
        HRESULT hr = dev_->CreateInputLayout(elems, UINT(n), vs->blob.data(), vs->blob.size(), &layout);
        if (FAILED(hr))
            RERROR("d3d11", "CreateInputLayout failed: 0x%08x (vs=%p, elems=%d)", static_cast<unsigned int>(hr),
                   (void*)vs, n);
    }
    if (layout && count >= 0 && count <= 16) {
        last_layout_rates_ = rates;
        last_layout_vs_id_ = vs->id;
        last_layout_attrib_count_ = count;
        last_layout_default_slot_ = default_slot;
        last_layout_ptr_ = layout;
        if (count > 0) std::memcpy(last_layout_attribs_, attribs, size_t(count) * sizeof(VertexAttrib));
    }
    return layout;
}

void D3D11Device::draw(const DrawCall& c) {
    auto* vs = static_cast<D3DProgram*>(c.vs);
    auto* ps = static_cast<D3DProgram*>(c.ps);
    if (!vs || !vs->vs || !c.index_count || !c.instance_count) return;
    bind_targets();
    int default_slot = -1;
    uint16_t rates = 0;
    for (int i = 0; i < c.stream_count && i < 15; ++i) rates |= uint16_t(c.streams[i].instanced) << i;
    ID3D11InputLayout* layout = input_layout(vs, c.attribs, c.attrib_count, rates, default_slot);
    if (!layout) return;
    if (cur_layout_ != layout) {
        ctx_->IASetInputLayout(layout);
        cur_layout_ = layout;
        counters().state_changes++;
    }
    for (int i = 0; i < c.stream_count && i < 15; i++) {
        auto* b = static_cast<D3DBuffer*>(c.streams[i].buffer);
        const uint64_t bid = b ? b->id : 0;
        UINT stride = c.streams[i].stride, offset = c.streams[i].offset;
        BoundVB& cur = cur_vb_[i];
        if (!cur.set || cur.id != bid || cur.stride != stride || cur.offset != offset) {
            ID3D11Buffer* buf = b ? b->buf : nullptr;
            ctx_->IASetVertexBuffers(UINT(i), 1, &buf, &stride, &offset);
            cur = {bid, stride, offset, true};
            counters().state_changes++;
        }
    }
    if (default_slot >= 0) {
        BoundVB& cur = cur_vb_[default_slot];
        if (!cur.set || cur.id != UINT64_MAX || cur.stride != 0 || cur.offset != 0) {
            UINT stride = 0, offset = 0;
            ctx_->IASetVertexBuffers(UINT(default_slot), 1, &defaults_, &stride, &offset);
            cur = {UINT64_MAX, 0, 0, true};
            counters().state_changes++;
        }
    }
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    if (c.topology == Topology::Lines) topo = D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
    else if (c.topology == Topology::LineStrip) topo = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
    else if (c.topology == Topology::Points) topo = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
    if (cur_topo_ != topo) {
        ctx_->IASetPrimitiveTopology(topo);
        cur_topo_ = topo;
        counters().state_changes++;
    }
    if (cur_vs_id_ != vs->id) {
        ctx_->VSSetShader(vs->vs, nullptr, 0);
        cur_vs_id_ = vs->id;
        counters().state_changes++;
    }
    const uint64_t ps_id = ps ? ps->id : 0;
    if (!ps_bound_ || cur_ps_id_ != ps_id) {
        ctx_->PSSetShader(ps ? ps->ps : nullptr, nullptr, 0);
        cur_ps_id_ = ps_id;
        ps_bound_ = true;
        counters().state_changes++;
    }
    ID3D11BlendState* bs = blend_state(draw_blend(ps, c.state.blend));
    if (cur_blend_ != bs) {
        const float factor[4] = {0, 0, 0, 0};
        ctx_->OMSetBlendState(bs, factor, 0xffffffffu);
        cur_blend_ = bs;
        counters().state_changes++;
    }
    ID3D11DepthStencilState* ds = depth_state(c.state);
    const UINT sref = c.state.stencil.enabled ? c.state.stencil.ref : 0u;
    if (cur_ds_ != ds || cur_stencil_ref_ != sref) {
        ctx_->OMSetDepthStencilState(ds, sref);
        cur_ds_ = ds;
        cur_stencil_ref_ = sref;
        counters().state_changes++;
    }
    ID3D11RasterizerState* rs = raster_state(c.state);
    if (cur_raster_ != rs) {
        ctx_->RSSetState(rs);
        cur_raster_ = rs;
        counters().state_changes++;
    }
    ID3D11Query* cost_q = nullptr;
    if (cost_enabled_) {
        if (!cost_free_.empty()) {
            cost_q = cost_free_.back();
            cost_free_.pop_back();
        } else {
            D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION, 0};
            if (FAILED(dev_->CreateQuery(&qd, &cost_q))) cost_q = nullptr;
        }
        if (cost_q) ctx_->Begin(cost_q);
    }
    if (c.index_buffer) {
        auto* ib = static_cast<D3DBuffer*>(c.index_buffer);
        const DXGI_FORMAT fmt = c.index32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
        if (cur_ib_id_ != ib->id || cur_ib_fmt_ != fmt) {
            ctx_->IASetIndexBuffer(ib->buf, fmt, 0);
            cur_ib_id_ = ib->id;
            cur_ib_fmt_ = fmt;
            counters().state_changes++;
        }
        if (c.instance_count > 1)
            ctx_->DrawIndexedInstanced(c.index_count, c.instance_count, c.first_index, c.base_vertex, 0);
        else
            ctx_->DrawIndexed(c.index_count, c.first_index, c.base_vertex);
    } else if (c.instance_count > 1) {
        ctx_->DrawInstanced(c.index_count, c.instance_count, c.first_index, 0);
    } else {
        ctx_->Draw(c.index_count, c.first_index);
    }
    if (cost_q) {
        ctx_->End(cost_q);
        cost_op(gpu_cost::OpKind::Draw, &c, 0, cost_q);
    }
    counters().draws++;
}

bool D3D11Device::draw_indexed_ranges(const DrawCall& c, const DrawIndexRange* ranges, size_t range_count) {
    if (!ranges || !range_count) return false;
    if (range_count == 1 || c.instance_count != 1 || !c.index_buffer || cost_enabled_) {
        return Device::draw_indexed_ranges(c, ranges, range_count);
    }
    size_t first = 0;
    while (first < range_count && !ranges[first].index_count) ++first;
    if (first >= range_count) return false;
    DrawCall head = c;
    head.first_index = ranges[first].first_index;
    head.index_count = ranges[first].index_count;
    if (!draw_checked(head)) return false;
    gfx::Counters& ctr = counters();
    for (size_t i = first + 1; i < range_count; ++i) {
        if (!ranges[i].index_count) continue;
        ctx_->DrawIndexed(ranges[i].index_count, ranges[i].first_index, c.base_vertex);
        ctr.draws++;
    }
    return true;
}

void D3D11Device::cost_op(gpu_cost::OpKind kind, const DrawCall* c, uint64_t pixels, ID3D11Query* q) {
    gpu_cost::Op op;
    op.kind = kind;
    op.label = gpu_cost::current_label();
    op.target = color_ ? color_->id : depth_ ? depth_->id : 0;
    target_size(op.target_w, op.target_h);
    op.pixels = pixels;
    if (c) {
        op.program = gpu_cost::program_index(c->ps);
        const BlendState blend = draw_blend(c->ps, c->state.blend);
        op.blend = blend.enabled();
        op.color = blend.write_mask != 0 && (color_ || !depth_);
        op.vertices = c->index_count * c->instance_count;
    }
    cost_cur_.ops.push_back(op);
    cost_cur_.queries.push_back(q);
}

void D3D11Device::cost_poll(bool wait) {
    if (!cost_enabled_) return;
    if (wait && !cost_cur_.ops.empty()) {
        cost_cur_.frame = gpu_cost::current_frame();
        cost_cur_.screen_w = bb_width_;
        cost_cur_.screen_h = bb_height_;
        cost_pending_.push_back(std::move(cost_cur_));
        cost_cur_ = CostFrame{};
    }
    // Oldest first; a frame waits until every query of it is in. The queries are read without flushing, so reading
    // them changes nothing in how the frames are submitted; only at the end, or 64 frames behind, does it wait.
    size_t done = 0;
    for (; done < cost_pending_.size(); done++) {
        CostFrame& f = cost_pending_[done];
        const bool must = wait || cost_pending_.size() - done > 64;
        bool ready = true;
        for (size_t i = 0; i < f.queries.size(); i++) {
            ID3D11Query* q = f.queries[i];
            if (!q) continue;
            UINT64 samples = 0;
            HRESULT hr;
            const auto t0 = std::chrono::steady_clock::now();
            const UINT flags = must ? 0 : D3D11_ASYNC_GETDATA_DONOTFLUSH;
            while ((hr = ctx_->GetData(q, &samples, sizeof samples, flags)) == S_FALSE && must) {
                if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) break;
            }
            if (hr != S_OK) {
                if (must) {
                    RWARN("d3d11", "RADICAL_GPU_COST: a draw's occlusion query never finished; counted as 0 pixels");
                    f.ops[i].pixels = 0;
                    cost_free_.push_back(q);
                    f.queries[i] = nullptr;
                    continue;
                }
                ready = false;
                break;
            }
            f.ops[i].pixels = samples;
            cost_free_.push_back(q);
            f.queries[i] = nullptr;
        }
        if (!ready) break;
        gpu_cost::frame_done(f.frame, f.ops, f.screen_w, f.screen_h);
    }
    if (done) cost_pending_.erase(cost_pending_.begin(), cost_pending_.begin() + ptrdiff_t(done));
}

void D3D11Device::present(int vsync) {
    if (cost_enabled_) {
        cost_cur_.frame = gpu_cost::current_frame();
        cost_cur_.screen_w = bb_width_;
        cost_cur_.screen_h = bb_height_;
        cost_pending_.push_back(std::move(cost_cur_));
        cost_cur_ = CostFrame{};
        cost_poll(false);
    }
#if defined(_WIN32) || defined(__SWITCH__)
    if (!swap_) return;
    [[maybe_unused]] const HRESULT hr = swap_->Present(UINT(vsync < 0 ? 0 : vsync > 4 ? 4 : vsync), 0);
#ifdef __SWITCH__
    if (FAILED(hr) && !present_failed_) RERROR("d3d11", "Present failed: 0x%08x", unsigned(hr));
    present_failed_ = FAILED(hr);
#endif
    // The flip model unbinds the back buffer.
    targets_dirty_ = true;
    start_backbuffer_frame();
#else
    (void)vsync;
    if (frame_swap_ && !frame_swap_failed_) {
        // Ends DXVK's frame and flushes (D3D11SwapChain::PresentImage), even when the window can't be presented to.
        const auto t0 = std::chrono::steady_clock::now();
        HRESULT hr = frame_swap_->Present(0, 0, nullptr);
        present_wait_ = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (SUCCEEDED(hr)) {
            start_backbuffer_frame();
            return;
        }
        RWARN("d3d11", "frame swap chain Present failed (0x%08x); flushing only from now on",
              static_cast<unsigned int>(hr));
        frame_swap_failed_ = true;
    }
    if (ctx_) ctx_->Flush();
    start_backbuffer_frame();
#endif
}

// Each frame's back buffer starts as the Vita's display does (device_gxm.cpp: the display's depth-stencil surface has
// background depth 0 and no force-load, so every scene starts at reversed-Z far with stencil 0): colour 0, depth 0
// and stencil 0. Nothing else defines them: the flip model leaves the back buffer's contents undefined after Present,
// and the back buffer's own depth-stencil is cleared only by a camera that renders straight to the screen. A game whose
// cameras render into textures and blit would otherwise test its overlay UI's stencil and depth against whatever memory
// the buffer was made on, and two runs of one build could draw different frames.
void D3D11Device::start_backbuffer_frame() {
    if (bb_rtv_) {
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        ctx_->ClearRenderTargetView(bb_rtv_, zero);
    }
    if (bb_depth_.dsv) ctx_->ClearDepthStencilView(bb_depth_.dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
}

bool D3D11Device::create_backbuffer_views(int width, int height) {
#if defined(_WIN32) || defined(__SWITCH__)
    HRESULT hr = swap_->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb_tex_));
    if (FAILED(hr) || !bb_tex_) {
        RERROR("d3d11", "GetBuffer %dx%d failed: 0x%08x", width, height, static_cast<unsigned int>(hr));
        return false;
    }
#else
    D3D11_TEXTURE2D_DESC cd = {};
    cd.Width = UINT(width);
    cd.Height = UINT(height);
    cd.MipLevels = 1;
    cd.ArraySize = 1;
    cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cd.SampleDesc.Count = 1;
    cd.Usage = D3D11_USAGE_DEFAULT;
    cd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = dev_->CreateTexture2D(&cd, nullptr, &bb_tex_);
    if (FAILED(hr) || !bb_tex_) {
        RERROR("d3d11", "offscreen backbuffer CreateTexture2D %dx%d failed: 0x%08x", width, height,
               static_cast<unsigned int>(hr));
        return false;
    }
#endif
    hr = dev_->CreateRenderTargetView(bb_tex_, nullptr, &bb_rtv_);
    if (FAILED(hr) || !bb_rtv_) {
        RERROR("d3d11", "backbuffer CreateRenderTargetView %dx%d failed: 0x%08x", width, height,
               static_cast<unsigned int>(hr));
        return false;
    }
    bb_width_ = width;
    bb_height_ = height;

    D3D11_TEXTURE2D_DESC dd = {};
    dd.Width = UINT(width);
    dd.Height = UINT(height);
    dd.MipLevels = 1;
    dd.ArraySize = 1;
    dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dd.SampleDesc.Count = 1;
    dd.Usage = D3D11_USAGE_DEFAULT;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    hr = dev_->CreateTexture2D(&dd, nullptr, &bb_depth_.tex);
    if (FAILED(hr) || !bb_depth_.tex) {
        RERROR("d3d11", "backbuffer depth CreateTexture2D %dx%d failed: 0x%08x", width, height,
               static_cast<unsigned int>(hr));
        return false;
    }
    hr = dev_->CreateDepthStencilView(bb_depth_.tex, nullptr, &bb_depth_.dsv);
    if (FAILED(hr) || !bb_depth_.dsv) {
        RERROR("d3d11", "backbuffer CreateDepthStencilView %dx%d failed: 0x%08x", width, height,
               static_cast<unsigned int>(hr));
        return false;
    }
    bb_depth_.desc.width = width;
    bb_depth_.desc.height = height;
    bb_depth_.desc.format = Format::D24S8;
    start_backbuffer_frame();
    return true;
}

void D3D11Device::resize(int width, int height) {
#if defined(_WIN32) || defined(__SWITCH__)
    if (!swap_ || width <= 0 || height <= 0) return;
#else
    if (!dev_ || width <= 0 || height <= 0) return;
#endif
    if (width != bb_width_ || height != bb_height_) {
        // Every reference to the old buffers goes before ResizeBuffers.
        ctx_->OMSetRenderTargets(0, nullptr, nullptr);
        release(bb_rtv_);
        release(bb_tex_);
        release(bb_depth_.dsv);
        release(bb_depth_.tex);
        ctx_->Flush();
#if defined(_WIN32) || defined(__SWITCH__)
        HRESULT hr = swap_->ResizeBuffers(0, UINT(width), UINT(height), DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(hr)) RWARN("d3d11", "ResizeBuffers %dx%d failed: 0x%08x", width, height, unsigned(hr));
#endif
        if (!create_backbuffer_views(width, height)) {
            RERROR("d3d11", "resize %dx%d: recreating backbuffer views failed", width, height);
        }
        targets_dirty_ = true;
        RLOG("d3d11", "back buffer %dx%d", width, height);
    }
#ifdef _WIN32
    RECT client;
    GetClientRect(hwnd, &client);
    if (client.right - client.left != width || client.bottom - client.top != height) {
        DWORD style = DWORD(GetWindowLongPtrW(hwnd, GWL_STYLE)), ex = DWORD(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
        RECT r = {0, 0, width, height};
        AdjustWindowRectEx(&r, style, FALSE, ex);
        SetWindowPos(hwnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
#endif
}

bool D3D11Device::pump_events() {
#ifdef _WIN32
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
#elif defined(__SWITCH__)
    if (!appletMainLoop()) closed = true;
#endif
    return !closed;
}

// One channel of DXGI_FORMAT_R11G11B10_FLOAT: an unsigned float with a 5-bit exponent (bias 15) and `mantissa` bits.
float small_float_to_float(uint32_t v, int mantissa) {
    uint32_t e = v >> mantissa, m = v & ((1u << mantissa) - 1u);
    float frac = float(m) / float(1u << mantissa);
    if (e == 0) return std::ldexp(frac, -14);
    if (e == 31) return m ? 0.0f : 65024.0f;  // NaN reads as 0, infinity as the largest value (clamped anyway)
    return std::ldexp(1.0f + frac, int(e) - 15);
}

bool D3D11Device::read_pixels(Texture* t, int x, int y, int width, int height, std::vector<uint8_t>& rgba) {
    ID3D11Texture2D* src = t ? static_cast<D3DTexture*>(t)->tex : bb_tex_;
    if (!src || width <= 0 || height <= 0) return false;
    D3D11_TEXTURE2D_DESC td;
    src->GetDesc(&td);
    bool bgra = td.Format == DXGI_FORMAT_B8G8R8A8_UNORM || td.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    bool rgba8 = td.Format == DXGI_FORMAT_R8G8B8A8_UNORM || td.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    bool r8 = td.Format == DXGI_FORMAT_R8_UNORM;  // read as (r, 0, 0, 1), as Unity reads a single-channel target
    // Half float (an HDR camera's target): each channel clamped to 0..1 and rounded to 8 bits, as Unity reads ARGBHalf
    // into an RGBA32 texture.
    bool half = td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    bool unorm16 = td.Format == DXGI_FORMAT_R16G16B16A16_UNORM;
    // Packed float (an HDR camera's target with the R11G11B10 tier mode): the same, alpha 1.
    bool packed = td.Format == DXGI_FORMAT_R11G11B10_FLOAT;
    if (!bgra && !rgba8 && !r8 && !half && !unorm16 && !packed) {
        RWARN("d3d11", "read_pixels: format %d not readable", int(td.Format));
        return false;
    }
    if (x < 0 || y < 0 || x + width > int(td.Width) || y + height > int(td.Height)) return false;
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Width = UINT(width);
    sd.Height = UINT(height);
    sd.MipLevels = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(dev_->CreateTexture2D(&sd, nullptr, &staging))) return false;
    D3D11_BOX box = {UINT(x), UINT(y), 0, UINT(x + width), UINT(y + height), 1};
    ctx_->CopySubresourceRegion(staging, 0, 0, 0, 0, src, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    bool ok = SUCCEEDED(ctx_->Map(staging, 0, D3D11_MAP_READ, 0, &m));
    if (ok) {
        rgba.resize(size_t(width) * height * 4);
        for (int row = 0; row < height; row++) {
            const uint8_t* s = static_cast<const uint8_t*>(m.pData) + size_t(row) * m.RowPitch;
            uint8_t* d = rgba.data() + size_t(row) * width * 4;
            if (r8) {
                for (int i = 0; i < width; i++) {
                    d[i * 4] = s[i];
                    d[i * 4 + 1] = d[i * 4 + 2] = 0;
                    d[i * 4 + 3] = 255;
                }
                continue;
            }
            if (packed) {
                const uint32_t* px = reinterpret_cast<const uint32_t*>(s);
                for (int i = 0; i < width; i++) {
                    uint32_t v = px[i];
                    const uint32_t ch[3] = {v & 0x7ffu, (v >> 11) & 0x7ffu, v >> 22};
                    for (int c = 0; c < 3; c++) {
                        float f = small_float_to_float(ch[c], c < 2 ? 6 : 5);
                        f = f > 0.0f ? (f < 1.0f ? f : 1.0f) : 0.0f;
                        d[i * 4 + c] = uint8_t(f * 255.0f + 0.5f);
                    }
                    d[i * 4 + 3] = 255;
                }
                continue;
            }
            if (unorm16) {
                const uint16_t* px = reinterpret_cast<const uint16_t*>(s);
                // 65535 = 255 * 257. Round each channel to its nearest 8-bit value.
                for (int i = 0; i < width * 4; ++i) d[i] = uint8_t((px[i] + 128u) / 257u);
                continue;
            }
            if (half) {
                const uint16_t* h = reinterpret_cast<const uint16_t*>(s);
                for (int i = 0; i < width * 4; i++) {
                    float v = unity_math::half_to_float(h[i]);
                    v = v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;  // NaN reads as 0
                    d[i] = uint8_t(v * 255.0f + 0.5f);
                }
                continue;
            }
            std::memcpy(d, s, size_t(width) * 4);
            if (bgra)
                for (int i = 0; i < width; i++) std::swap(d[i * 4], d[i * 4 + 2]);
        }
        ctx_->Unmap(staging, 0);
    }
    staging->Release();
    return ok;
}

void D3D11Device::copy_texture(Texture* src, Texture* dst) {
    auto* s = static_cast<D3DTexture*>(src);
    auto* d = static_cast<D3DTexture*>(dst);
    if (!s || !d || !s->tex || !d->tex) return;
    s->ever_used = true;
    d->ever_used = true;
    ctx_->CopySubresourceRegion(d->tex, 0, 0, 0, 0, s->tex, 0, nullptr);
    counters().copies++;
    if (cost_enabled_)
        cost_op(gpu_cost::OpKind::Copy, nullptr, uint64_t(d->desc.width) * uint64_t(d->desc.height), nullptr);
}

bool D3D11Device::copy_backbuffer(Texture* dst) {
    auto* d = static_cast<D3DTexture*>(dst);
    if (!d || !d->tex || !bb_tex_) return false;
    D3D11_TEXTURE2D_DESC bd, dd;
    bb_tex_->GetDesc(&bd);
    d->tex->GetDesc(&dd);
    if (bd.Width != dd.Width || bd.Height != dd.Height || bd.Format != dd.Format) return false;
    d->ever_used = true;
    ctx_->CopySubresourceRegion(d->tex, 0, 0, 0, 0, bb_tex_, 0, nullptr);
    counters().copies++;
    if (cost_enabled_) cost_op(gpu_cost::OpKind::Copy, nullptr, uint64_t(bd.Width) * uint64_t(bd.Height), nullptr);
    return true;
}

void D3D11Device::gpu_frame_begin(int frame) {
    if (!gpu_profile_enabled_ || gpu_frame_active_) return;
    GpuFrameSlot& slot = gpu_ring_[gpu_write_idx_];
    if (slot.pending) {
        // Ring full (GPU behind by kGpuRingSize frames): skip rather than stall.
        gpu_ring_skipped_++;
        return;
    }
    slot.frame = frame;
    slot.spans.clear();
    slot.open_stack.clear();
    slot.nested_depth = 0;
    slot.start_counters = counters();
    ctx_->Begin(slot.disjoint);
    ctx_->End(slot.frame_begin);
    gpu_frame_active_ = true;
}

void D3D11Device::gpu_stage_begin(GpuStage stage) {
    if (!gpu_profile_enabled_ || !gpu_frame_active_) return;
    GpuFrameSlot& slot = gpu_ring_[gpu_write_idx_];
    // Skip nested spans (e.g. HdrCopy inside PostProcess) so stage columns don't double-count.
    if (!slot.open_stack.empty()) {
        slot.nested_depth++;
        return;
    }
    size_t idx = slot.spans.size();
    if (idx >= kGpuMaxSpans) return;
    if (idx >= slot.span_pool.size()) {
        D3D11_QUERY_DESC td = {D3D11_QUERY_TIMESTAMP, 0};
        ID3D11Query* q0 = nullptr;
        ID3D11Query* q1 = nullptr;
        if (FAILED(dev_->CreateQuery(&td, &q0)) || FAILED(dev_->CreateQuery(&td, &q1))) {
            release(q0);
            release(q1);
            return;
        }
        slot.span_pool.push_back({q0, q1});
    }
    ctx_->End(slot.span_pool[idx].first);
    slot.spans.push_back({stage, idx, false});
    slot.open_stack.push_back(idx);
}

void D3D11Device::gpu_stage_end(GpuStage stage) {
    if (!gpu_profile_enabled_ || !gpu_frame_active_) return;
    GpuFrameSlot& slot = gpu_ring_[gpu_write_idx_];
    if (slot.nested_depth > 0) {
        slot.nested_depth--;
        return;
    }
    if (slot.open_stack.empty()) return;
    size_t idx = slot.open_stack.back();
    if (slot.spans[idx].stage != stage) return;
    slot.open_stack.pop_back();
    ctx_->End(slot.span_pool[slot.spans[idx].pool_idx].second);
    slot.spans[idx].closed = true;
}

void D3D11Device::gpu_frame_end() {
    if (!gpu_profile_enabled_ || !gpu_frame_active_) return;
    GpuFrameSlot& slot = gpu_ring_[gpu_write_idx_];
    while (!slot.open_stack.empty()) {
        size_t idx = slot.open_stack.back();
        slot.open_stack.pop_back();
        ctx_->End(slot.span_pool[slot.spans[idx].pool_idx].second);
        slot.spans[idx].closed = true;
    }
    ctx_->End(slot.frame_end);
    ctx_->End(slot.disjoint);
    slot.end_counters = counters();
    slot.pending = true;
    gpu_write_idx_ = (gpu_write_idx_ + 1) % kGpuRingSize;
    gpu_frame_active_ = false;
}

void D3D11Device::gpu_collect_timings(std::vector<GpuFrameTiming>& out, bool flush) {
    if (!gpu_profile_enabled_) return;
    for (size_t iter = 0; iter < kGpuRingSize; iter++) {
        GpuFrameSlot& slot = gpu_ring_[gpu_read_idx_];
        if (!slot.pending) break;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d = {};
        HRESULT hr = ctx_->GetData(slot.disjoint, &d, sizeof d, flush ? 0 : D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_FALSE && flush) {
            ctx_->Flush();
            const auto t0 = std::chrono::steady_clock::now();
            while (hr == S_FALSE && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500)) {
                sleep_ms(1);
                hr = ctx_->GetData(slot.disjoint, &d, sizeof d, 0);
            }
        }
        if (hr != S_OK) break;
        uint64_t t_start = 0, t_end = 0;
        const bool ok_frame = ctx_->GetData(slot.frame_begin, &t_start, sizeof t_start, 0) == S_OK &&
                              ctx_->GetData(slot.frame_end, &t_end, sizeof t_end, 0) == S_OK;
        if (ok_frame && !d.Disjoint && d.Frequency > 0) {
            const double to_ms = 1000.0 / double(d.Frequency);
            GpuFrameTiming row;
            row.frame = slot.frame;
            if (t_end >= t_start) row.stage_ms[int(GpuStage::Frame)] = float(double(t_end - t_start) * to_ms);
            for (const GpuSpan& sp : slot.spans) {
                if (!sp.closed) continue;
                uint64_t a = 0, b = 0;
                if (ctx_->GetData(slot.span_pool[sp.pool_idx].first, &a, sizeof a, 0) == S_OK &&
                    ctx_->GetData(slot.span_pool[sp.pool_idx].second, &b, sizeof b, 0) == S_OK && b >= a) {
                    const int s = int(sp.stage);
                    if (s >= 0 && s < int(GpuStage::Count)) row.stage_ms[s] += float(double(b - a) * to_ms);
                }
            }
            row.draws = uint32_t(slot.end_counters.draws - slot.start_counters.draws);
            row.rt_switches = uint32_t(slot.end_counters.rt_switches - slot.start_counters.rt_switches);
            row.state_changes = uint32_t(slot.end_counters.state_changes - slot.start_counters.state_changes);
            row.texture_binds = uint32_t(slot.end_counters.texture_binds - slot.start_counters.texture_binds);
            row.cb_uploads = uint32_t(slot.end_counters.cb_uploads - slot.start_counters.cb_uploads);
            row.copies = uint32_t(slot.end_counters.copies - slot.start_counters.copies);
            out.push_back(row);
        }
        slot.pending = false;
        gpu_read_idx_ = (gpu_read_idx_ + 1) % kGpuRingSize;
    }
}

}  // namespace

Device* device() {
    if (!g_tried) {
        g_tried = true;
        // Headless logic probes use the same path as a build without a graphics backend.
        const char* gfx = std::getenv("RADICAL_GFX");
        if (gfx && std::strcmp(gfx, "null") == 0) return nullptr;
        auto* d = new D3D11Device();
        g_device = d;
        if (!d->init(g_width, g_height, g_title.c_str())) {
            g_device = nullptr;
            delete d;
        }
    }
    return g_device;
}

void set_window_size(int width, int height) {
    if (g_tried) return;
    g_width = width;
    g_height = height;
}

Device* existing_device() { return g_device; }

void* native_window() {
#ifdef _WIN32
    return g_device ? g_device->hwnd : nullptr;
#elif defined(__SWITCH__)
    return g_device ? nwindowGetDefault() : nullptr;
#else
    return nullptr;
#endif
}

void set_window_hook(WindowHook hook) { g_hook = hook; }

const char* window_mode() {
    static std::string mode;
    if (mode.empty()) {
        const char* env = std::getenv("RADICAL_WINDOW");
#if defined(_WIN32) || defined(__SWITCH__)
        mode = env && *env ? env : "normal";
#else
        mode = env && *env ? env : "hidden";
#endif
        if (mode != "normal" && mode != "noactivate" && mode != "hidden") {
            RWARN("d3d11", "RADICAL_WINDOW=%s is not normal, noactivate or hidden; using hidden", mode.c_str());
            mode = "hidden";
        }
#if !defined(_WIN32) && !defined(__SWITCH__)
        if (mode == "normal" || mode == "noactivate") {
            RWARN("d3d11", "RADICAL_WINDOW=%s has no desktop window in headless Linux DXVK-native; rendering offscreen",
                  mode.c_str());
        }
#endif
    }
    return mode.c_str();
}

void set_window_title(const char* title) {
    g_title = title ? title : "Radical";
#ifdef _WIN32
    if (g_device && g_device->hwnd) SetWindowTextW(g_device->hwnd, widen(g_title).c_str());
#endif
}

}  // namespace radical::gfx
