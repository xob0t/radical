// The portable graphics device: what runtime/render needs from a GPU API, and no more.
//
// Backends: D3D11 (gfx/d3d11) on PC and sceGxm (gfx/gxm) on the Vita. Programs are opaque
// platform blobs (DXBC on PC, GXP on the Vita) that the renderer binds through the binding
// tables the game's own shader data carries, so the device never sees Unity concepts above
// "slot n of stage s". A backend whose programs bind by name (GXP) is told the names behind
// the slots when the program is made (ProgramLayout).
// Pipeline state uses Unity's own ShaderLab enum values (BlendMode, BlendOp, CompareFunction,
// CullMode, ColorWriteMask), so pass state goes through untranslated.
//
// Conventions:
// - Texture memory row 0 is the row sampled at v = 0, on every backend. The renderer keeps
//   Unity's rule that v = 0 is the bottom of an image.
// - Clip space is D3D's: x, y in [-1, 1] with +y up on the target, z in [0, 1]. The renderer
//   flips y itself when drawing into a texture, as Unity does on D3D.
// - All calls come from the main thread.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace radical::gfx {

enum class Format : uint8_t {
    Unknown,
    RGBA8,       // R8G8B8A8_UNorm
    RGBA8_SRGB,
    BGRA8,
    BGRA8_SRGB,
    R8,
    A8,          // single-channel alpha, sampled as (0, 0, 0, a)
    RG8,
    R16F,
    RG16F,
    RGBA16F,
    R32F,
    RG32F,
    RGBA32F,
    D16,
    D24S8,
    D32F,
    D32FS8,
    BC1,         // 4x4 blocks: DXT1
    BC3,         // DXT5
    BC4,
    BC5,
    BC7,
    RGBA4,       // 16-bit, R in the low nibble (GXM U4U4U4U4_ABGR); not on D3D11
    RG11B10F,    // packed unsigned floats, no alpha (reads 1): R and G 6-bit mantissas, B 5-bit; not on sceGxm
    RGBX8,       // 8-bit RGB, no alpha (reads 1): GXM X8U8U8U8_1BGR over an A8B8G8R8 colour surface; not on D3D11
    P4,          // 4-bit paletted (GXM P4_ABGR): 64B RGBA8 palette + ((w+1)/2)*h nibbles (low=even x, high=odd x); mips==1; not on D3D11
    P8,          // 8-bit paletted (GXM P8_ABGR): 1024B RGBA8 palette + w*h index bytes; mips==1; not on D3D11
    RGBA16_UNorm,  // four normalized 16-bit channels, including alpha
};
size_t format_bytes(Format f);  // bytes per pixel, or per 4x4 block for block formats (0 for sub-byte P4 / Unknown)
bool is_depth(Format f);
bool is_block(Format f);
bool is_paletted(Format f);
size_t palette_bytes(Format f);  // RGBA8 palette bytes prepended to paletted upload payloads (64 for P4, 1024 for P8, 0 otherwise)
size_t row_pitch(Format f, int width);            // bytes per row (per block row for block formats; packed index row for paletted)
size_t image_size(Format f, int width, int height);

enum class Stage : uint8_t { Vertex, Fragment, Count };
enum class Topology : uint8_t { Triangles, Lines, LineStrip, Points };

enum class Filter : uint8_t { Point, Bilinear, Trilinear, CompareBilinear };
enum class Wrap : uint8_t { Repeat, Clamp, Mirror, MirrorOnce };  // UnityEngine.TextureWrapMode

struct Sampler {
    Filter filter = Filter::Bilinear;
    Wrap wrap_u = Wrap::Repeat;
    Wrap wrap_v = Wrap::Repeat;
    uint8_t aniso = 1;
    Wrap wrap_w = Wrap::Clamp;
    bool operator==(const Sampler& o) const {
        return filter == o.filter && wrap_u == o.wrap_u && wrap_v == o.wrap_v && aniso == o.aniso && wrap_w == o.wrap_w;
    }
};

struct TextureDesc {
    int width = 0;
    int height = 0;
    int mips = 1;
    Format format = Format::RGBA8;
    bool render_target = false;  // colour target, or depth target for depth formats
    // Only in the device's fast texture memory (sceGxm: CDRAM): create_texture fails rather than
    // fall back to slower memory the CPU's heaps grow into (sceGxm: LPDDR). D3D11 ignores it.
    bool fast_memory_only = false;
    // Never invoke memory-reclaim handlers if the fast heap cannot fit this allocation immediately
    // (used by optional prewarm so it never evicts existing GPU resources or triggers GPU waits).
    bool no_reclaim = false;
    // Depth targets read directly as textures after the depth pass (D3D11 D32F; sceGxm tiled depth).
    bool sample_depth = false;
};

class Texture {
public:
    Texture() : alloc_id(next_alloc_id()) {}
    virtual ~Texture() = default;
    TextureDesc desc;
    // Monotonic non-zero identifier unique to this GPU allocation (guards cached borrowed pointers against ABA).
    uint64_t alloc_id = 0;

private:
    static uint64_t next_alloc_id() noexcept;
};

// A texture's memory image made ahead of its upload (Device::DeviceImageFn): its bytes, in memory the device chose
// and frees when the image goes.
class DeviceImage {
public:
    virtual ~DeviceImage() = default;
    const uint8_t* data() const { return data_; }
    uint8_t* mutable_data() { return data_; }
    size_t size() const { return size_; }
    void truncate(size_t n) {
        if (n < size_) size_ = n;
    }

protected:
    uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

enum class BufferKind : uint8_t { Vertex, Index };

// How the CPU writes a buffer.
//   Dynamic: rewritten often.
//            - update_buffer replaces the whole contents for draws in the current frame only:
//              a backend (sceGxm) may copy into a per-frame transient ring that is recycled
//              after present(), so buffers drawn on later frames without being updated each
//              frame must use write_buffer instead.
//            - write_buffer writes persistent buffer memory valid across frames until the next
//              write: offset 0 starts the buffer over (getting fresh backing memory if draws in
//              flight still read the old contents), and any other offset appends after what was
//              written since then.
//            Either way draws submitted earlier keep what they read.
//   Static:  written in parts, rarely, with write_buffer. A range written must not be read by
//            any draw the GPU hasn't finished: the caller waits for a fence (insert_fence /
//            fence_done) inserted after the last draw that read it. So a backend whose GPU reads
//            the memory directly (sceGxm) can copy straight into it.
enum class BufferUsage : uint8_t { Dynamic, Static };

class Buffer {
public:
    virtual ~Buffer() = default;
    BufferKind kind = BufferKind::Vertex;
    BufferUsage usage = BufferUsage::Dynamic;
    size_t size = 0;
};

// Vertex input semantics, by Unity's VertexAttribute order. A program lists the ones it reads.
enum class Semantic : uint8_t { Position, Normal, Tangent, Color, TexCoord, BlendWeight, BlendIndices, Other };

// Constant 4-float vertex attributes for channels a mesh lacks (bound with stride 0).
// Non-zero unit defaults for Normal (0, 0, 1) and Tangent (1, 0, 0, 1) avoid normalize(0) -> NaN
// in surface/PrePassBase shaders and form a right-handed basis (cross(N, T) * T.w = (0, 1, 0)).
inline constexpr float kDefaultVertexAttribs[16] = {
    0.f, 0.f, 0.f, 0.f,  // offset 0:  default (Position, TexCoord, ...)
    1.f, 1.f, 1.f, 1.f,  // offset 16: Color (white)
    0.f, 0.f, 1.f, 0.f,  // offset 32: Normal
    1.f, 0.f, 0.f, 1.f,  // offset 48: Tangent
};

inline constexpr uint32_t default_vertex_attrib_offset(Semantic s) {
    switch (s) {
        case Semantic::Color: return 16;
        case Semantic::Normal: return 32;
        case Semantic::Tangent: return 48;
        default: return 0;
    }
}

struct ProgramInput {
    Semantic semantic = Semantic::Other;
    uint8_t index = 0;    // TEXCOORD index
    uint8_t register_ = 0;
    uint8_t components = 4;  // how many the program reads (mask width)
};

// System values a program reads, which the GPU generates per vertex or per primitive.
enum SystemValueBits : uint32_t {
    kReadsVertexId = 1,     // SV_VertexID
    kReadsInstanceId = 2,   // SV_InstanceID
    kReadsPrimitiveId = 4,  // SV_PrimitiveID
    kReadsOtherSystemValue = 8,  // any other the GPU generates (not position, face, sample, ...)
};

// The renderer's binding model for one program, by name: each constant-buffer member's slot,
// byte offset and size, and each texture's slot (and its sampler's). Built from the game's own
// reflection data (render/shader.cpp). D3D11 binds by register and ignores it; sceGxm maps its
// GXP parameters onto it by name.
struct ProgramLayout {
    struct Constant {
        std::string name;
        int slot = 0;
        int offset = 0;  // bytes into the slot's buffer
        int bytes = 0;   // bytes the renderer writes there
    };
    struct TextureSlot {
        std::string name;
        int slot = 0;
        int sampler_slot = -1;  // -1: the texture's own slot
    };
    std::vector<Constant> constants;
    std::vector<TextureSlot> textures;
};

struct BlendState {
    // UnityEngine.Rendering.BlendMode: 0 Zero, 1 One, 2 DstColor, 3 SrcColor, 4 OneMinusDstColor,
    // 5 SrcAlpha, 6 OneMinusSrcColor, 7 DstAlpha, 8 OneMinusDstAlpha, 9 SrcAlphaSaturate,
    // 10 OneMinusSrcAlpha.
    uint8_t src = 1, dst = 0, src_alpha = 1, dst_alpha = 0;
    uint8_t op = 0, op_alpha = 0;  // BlendOp: 0 Add, 1 Subtract, 2 ReverseSubtract, 3 Min, 4 Max
    uint8_t write_mask = 15;       // ColorWriteMask: 1 A, 2 B, 4 G, 8 R
    bool enabled() const { return !(src == 1 && dst == 0 && src_alpha == 1 && dst_alpha == 0 && op == 0 && op_alpha == 0); }
};

// Explicit shader buffers are independent of the Unity constant slots. GXP describes
// the buffer and its named members in separate parameter records.
struct UniformBufferLayout {
    struct Member {
        std::string name;
        uint32_t offset, components, elements;
        bool f32;
    };
    uint32_t slot, bytes;
    std::string name;
    std::vector<Member> members;
};

struct UniformBufferBinding {
    Stage stage;
    uint32_t slot;
    const void* data;
    size_t size;
    const UniformBufferBinding* next = nullptr;
};

class Program {
public:
    virtual ~Program() = default;
    // A backend without compiled sampler reflection must assume every declared texture is read.
    virtual bool reads_texture_slot(int) const { return true; }
    // Match names from the compiled program, including buffer members. No reflection
    // (nullopt) is distinct from a program with no uniforms (false).
    virtual std::optional<bool> reads_any_uniform(bool (*)(std::string_view)) const { return std::nullopt; }
    // Plan construction only. Keep all Unity constant writes unless the backend
    // can rule out a read, including by the vertex shader of a fragment program.
    virtual bool reads_constant_range(int /*slot*/, uint32_t /*offset*/, uint32_t /*bytes*/,
                                      const Program* /*paired_vs*/) const { return true; }
    Stage stage = Stage::Vertex;
    std::string debug_name;
    std::vector<UniformBufferLayout> uniform_buffers;
    const UniformBufferLayout* uniform_buffer(uint32_t slot) const {
        for (const auto& b : uniform_buffers)
            if (b.slot == slot) return &b;
        return nullptr;
    }
    std::vector<ProgramInput> inputs;  // vertex programs: the attributes they read
    uint32_t system_values = 0;        // SystemValueBits of the generated values it reads
    // Fragment programs: writes custom depth (DXBC OSGN SV_Depth* / GXM depth replace).
    bool writes_depth = false;
    // Fragment programs: may discard/clip fragments (DXBC SHDR/SHEX discard / GXM discard).
    // Defaults to true conservatively so unparsed/mock programs never relax depth-write guards.
    bool may_discard = true;
    // Fragment programs: draw with `blend`'s factors and ops instead of the draw state's (its write mask stays). Set
    // for a port's Cg program that draws a GrabPass blend mode with the blend unit (render/program_source.h).
    bool blend_override = false;
    BlendState blend;
};

// The blend a draw with fragment program `ps` runs: the draw's, or the program's override with the draw's write mask.
inline BlendState draw_blend(const Program* ps, const BlendState& state) {
    if (!ps || !ps->blend_override) return state;
    BlendState b = ps->blend;
    b.write_mask = state.write_mask;
    return b;
}

// UnityEngine.Rendering.VertexAttributeFormat.
enum class AttribFormat : uint8_t {
    Float32, Float16, UNorm8, SNorm8, UNorm16, SNorm16, UInt8, SInt8, UInt16, SInt16, UInt32, SInt32
};
size_t attrib_format_bytes(AttribFormat f);

struct VertexAttrib {
    Semantic semantic = Semantic::Position;
    uint8_t index = 0;
    AttribFormat format = AttribFormat::Float32;
    uint8_t dim = 4;
    uint8_t stream = 0;
    uint16_t offset = 0;
};

struct VertexStream {
    Buffer* buffer = nullptr;
    uint32_t stride = 0;  // 0: every vertex reads the same element (constant attribute)
    uint32_t offset = 0;
    bool instanced = false;  // Step once per instance, independent of base_vertex.
};

// Pass state, in ShaderLab's values.

struct StencilFace {
    // CompareFunction: 8 Always; StencilOp: 0 Keep, 1 Zero, 2 Replace, 3 IncrSat, 4 DecrSat, 5 Invert, 6 IncrWrap, 7 DecrWrap.
    uint8_t comp = 8;
    uint8_t pass = 0;
    uint8_t fail = 0;
    uint8_t zfail = 0;
};

struct StencilState {
    bool enabled = false;
    uint8_t ref = 0;
    uint8_t read_mask = 255;
    uint8_t write_mask = 255;
    StencilFace front;
    StencilFace back;
};

struct PipelineState {
    BlendState blend;
    // CompareFunction: 0 Disabled, 1 Never, 2 Less, 3 Equal, 4 LessEqual, 5 Greater, 6 NotEqual,
    // 7 GreaterEqual, 8 Always.
    uint8_t ztest = 4;
    bool zwrite = true;
    uint8_t cull = 2;          // CullMode: 0 Off, 1 Front, 2 Back
    bool front_ccw = false;    // true while drawing into a texture (the y flip turns winding)
    bool depth_clip = true;
    float offset_factor = 0, offset_units = 0;
    bool scissor = false;
    StencilState stencil;
};

struct Viewport {
    int x = 0, y = 0, width = 0, height = 0;  // in target pixels, y down from the top
};

struct DrawIndexRange {
    uint32_t first_index = 0;
    uint32_t index_count = 0;
};

struct DrawCall;
// A renderer may defer vertex selection until it knows the actual pass variant.
// Resolve before submitting or queuing the draw. No backend retains this source.
struct VertexSource {
    virtual bool resolve(Program* vs, DrawCall& call) = 0;
    // True when two vertex programs resolve to identical vertex-position evaluation
    // (e.g. both GPU-skinned or both CPU-skinned for SkinDraw).
    virtual bool same_position_path(Program* /*a*/, Program* /*b*/) const { return false; }
};

struct DrawCall {
    VertexSource* vertex_source = nullptr;
    // Borrowed until draw returns. Backends without secondary reflection ignore these.
    const UniformBufferBinding* uniform_buffers = nullptr;
    bool resolve_vertices(Program* program) {
        auto* source = vertex_source;
        vertex_source = nullptr;
        return !source || source->resolve(program, *this);
    }
    Program* vs = nullptr;
    Program* ps = nullptr;
    PipelineState state;
    const VertexAttrib* attribs = nullptr;
    int attrib_count = 0;
    VertexStream streams[16];
    int stream_count = 0;
    Buffer* index_buffer = nullptr;  // null: non-indexed draw of index_count vertices
    bool index32 = false;
    Topology topology = Topology::Triangles;
    // Optional precomputed presence bitmask of vertex attribute semantics (set by Mesh::geometry
    // so hot lit paths skip scanning `attribs[0..attrib_count)`). Zero means unknown / scan attribs.
    static constexpr uint8_t kSemanticMaskValid = 0x80u;
    static constexpr uint8_t kSemanticNormal = 0x02u;
    static constexpr uint8_t kSemanticTangent = 0x04u;
    uint8_t present_semantics = 0;
    uint32_t index_count = 0;
    uint32_t first_index = 0;
    int32_t base_vertex = 0;
    uint32_t instance_count = 1;
};

// The portable limit uses a 16-bit instance stream and a 32-bit total index count.
inline constexpr uint32_t max_instances(uint32_t index_count) {
    return index_count > 65535u ? UINT32_MAX / index_count : 65535u;
}

class Device {
public:
    virtual ~Device() = default;
    virtual bool supports_uniform_buffers() const { return false; }
    virtual bool supports_instancing() const { return false; }

    // --- resources ---
    // data: mip 0 rows, tightly packed unless pitch is given (bytes per row). May be null.
    virtual std::unique_ptr<Texture> create_texture(const TextureDesc& desc, const void* data = nullptr, size_t pitch = 0) = 0;
    virtual void update_texture(Texture* t, int mip, const void* data, size_t pitch = 0) = 0;
    virtual void generate_mips(Texture* t) = 0;
    // Static cube. Read one tightly packed face mip at a time during creation, in
    // +X, -X, +Y, -Y, +Z, -Z order. Unsupported devices leave the texture absent.
    using CubeReader = std::function<bool(int face, int mip, std::vector<uint8_t>& pixels)>;
    virtual std::unique_ptr<Texture> create_cubemap(const TextureDesc&, const CubeReader&) { return nullptr; }
    // Sample a depth cube as a single texture and render to one face at a time.
    virtual std::unique_ptr<Texture> create_depth_cube(int) { return nullptr; }
    virtual void set_depth_face(Texture*, int) {}
    // Immutable, single-level sampled volume. Rows run along X, slices along Z.
    virtual std::unique_ptr<Texture> create_volume(const TextureDesc&, int, const std::vector<uint8_t>&) {
        return nullptr;
    }
    // A texture's whole mip chain as the device's memory holds it, made ahead of its upload (sceGxm: the swizzled
    // levels, laid out as create_texture lays them out), so the upload is a plain copy. A device whose layout is the
    // data's own, or that has no such layout for this description, has no function or returns null.
    //   DeviceImageInput: layout of the `chain` bytes passed to DeviceImageFn (Linear: tightly packed row-major /
    //   block-row-major per mip; GxmSwizzled: DXT levels already in GXM's Morton swizzled layout, gxm_image.h).
    //   DeviceImageFn: `chain` is mip 0 onward, `chain_bytes` long, for a texture of description `d` (not a render
    //   target). The image is in memory the device picks for the copy (sceGxm: a main-memory block of its own,
    //   outside the C heap). Called on any thread, with no device state.
    //   accepts_device_image_input: whether upload_device_image() accepts raw bytes already in `input` layout
    //   without CPU swizzling (sceGxm: true for GxmSwizzled; D3D11: false, requires linear rows).
    //   upload_device_image: what the function made for `t`'s description (or a DeviceImage holding bytes already in
    //   an accepted layout), copied into `t` whole; every level it holds is sampled from then on. False, with nothing
    //   written, if `image` isn't that.
    enum class DeviceImageInput : uint8_t { Linear = 0, GxmSwizzled = 1 };
    using DeviceImageFn = std::unique_ptr<DeviceImage> (*)(const TextureDesc& d, const uint8_t* chain,
                                                            size_t chain_bytes, DeviceImageInput input);
    virtual DeviceImageFn device_image_fn() const { return nullptr; }
    virtual bool accepts_device_image_input(DeviceImageInput input) const {
        (void)input;
        return false;
    }
    virtual bool upload_device_image(Texture* t, const DeviceImage& image) {
        (void)t;
        (void)image;
        return false;
    }
    // Allocates a temporary CPU-readable/writable decode scratch buffer of `bytes` in device-chosen memory outside
    // the main C heap (sceGxm: an unmapped CDRAM kernel memblock) when C-heap headroom is too tight to decode a
    // large texture in place. Returns nullptr if unsupported or insufficient device memory is available.
    // The caller must release the returned DeviceImage as soon as GPU upload finishes.
    virtual std::unique_ptr<DeviceImage> alloc_texture_decode_scratch(size_t bytes) {
        (void)bytes;
        return nullptr;
    }
    // A buffer (see BufferUsage). data, if given, is its initial contents (size bytes).
    virtual std::unique_ptr<Buffer> create_buffer(BufferKind kind, size_t size, const void* data = nullptr,
                                                  BufferUsage usage = BufferUsage::Dynamic) = 0;
    // Dynamic buffers: replaces the contents with size bytes for the current frame (see
    // BufferUsage::Dynamic; use write_buffer(b, 0, ...) when contents must survive across
    // frames without re-uploading). False if nothing was written (contents are then unchanged).
    virtual bool update_buffer(Buffer* b, const void* data, size_t size) = 0;
    // Map a fresh range of a Static ring for sequential, write-only CPU access. The caller
    // owns synchronization and must unmap on the render thread before any other device use.
    // A null result leaves the range available for write_buffer.
    virtual uint8_t* map_ring_write(Buffer*, size_t, size_t) { return nullptr; }
    virtual void unmap_ring_write(Buffer*, size_t) {}
    // Writes size bytes at offset into persistent buffer memory (see BufferUsage for the rules
    // of each kind). False if nothing was written (the range's contents are then unchanged).
    virtual bool write_buffer(Buffer* b, size_t offset, const void* data, size_t size) = 0;
    // GPU fences. insert_fence marks the point after every command submitted so far and returns
    // its number (increasing, never 0); fence_done(n) is true once the GPU has finished
    // everything submitted before fence n. Once true it stays true. (D3D11: event queries;
    // sceGxm: notifications.)
    virtual uint64_t insert_fence() = 0;
    virtual bool fence_done(uint64_t fence) = 0;
    // Waits until fence_done(fence); false if it can't (a fence the device hasn't submitted and
    // can't submit without breaking the work in progress, or a GPU that doesn't finish).
    virtual bool wait_fence(uint64_t fence) { return fence_done(fence); }
    // The fence after which a texture destroyed now has given its memory back: once the GPU is
    // done with what has used it.
    // Unbinds `t` wherever the device still has it bound, so destroying it frees it.
    virtual uint64_t release_fence(Texture*) { return insert_fence(); }
    // The fence of the last submitted or pending work that used `t` (0: none, or not tracked).
    virtual uint64_t texture_fence(const Texture*) { return 0; }
    // Whether wait_fence(fence) can finish without breaking the work in progress (sceGxm: not for
    // the scene in progress, whose depth would be lost).
    virtual bool fence_waitable(uint64_t) { return true; }
    // The device memory a texture with this description takes, as the backend allocates it (row
    // padding and allocation granules included), and what an existing texture took.
    virtual size_t texture_memory_for(const TextureDesc& d) { return image_size(d.format, d.width, d.height); }
    virtual size_t texture_memory(const Texture* t) { return t ? texture_memory_for(t->desc) : 0; }
    // Whether `t` resides in the backend's fast texture memory (sceGxm: CDRAM; true elsewhere).
    virtual bool texture_in_fast_memory(const Texture* t) const {
        (void)t;
        return true;
    }
    // Whether `t` has ever been sampled, rendered into, copied, or read back since creation.
    virtual bool texture_ever_used(const Texture* t) const {
        (void)t;
        return false;
    }
    // Pre-allocates shared texture memory blocks for `additional_bytes` of upcoming texture uploads
    // (plus working-set headroom) without violating backend free-memory reserves. Returns the
    // reserved shared bytes after prewarm (0 if the backend does not prewarm).
    virtual size_t prewarm_texture_working_set(size_t additional_bytes) {
        (void)additional_bytes;
        return 0;
    }
    // Reserve empty shared memory for upcoming uploads. A zero request drops an unused reserve.
    // No texture is made or kept alive here.
    virtual void reserve_texture_uploads(uint64_t /*total_bytes*/, size_t /*largest_bytes*/) {}
    // Whether the device has enough fast texture memory headroom to admit an optional prewarm
    // upload of `next_bytes` without spilling to slower memory or starving render targets (true
    // by default on PC). `speculative_inactive` marks textures only reachable from currently
    // inactive scene objects, which keep a larger reserve floor than active scene textures.
    virtual bool can_prewarm_textures(size_t next_bytes = 0, bool speculative_inactive = false) const {
        (void)next_bytes;
        (void)speculative_inactive;
        return true;
    }
    // The largest texture side create_texture accepts (D3D11: 16384; sceGxm: 4096).
    virtual int max_texture_side() const { return 16384; }
    // The largest cubemap face side create_cubemap accepts without stepping down the asset's mip
    // chain (sceGxm caps large uncompressed cubemaps so a single 6-face chain doesn't exhaust CDRAM).
    virtual int max_cubemap_side(Format) const { return max_texture_side(); }
    // Whether create_texture can make a texture of this description (format and size) and sample it. The renderer
    // decodes block formats a device can't take to RGBA8 first (render/bc_decode.h). (sceGxm: no BC7 or RGBA32F, and
    // block formats need power-of-two sides.)
    virtual bool texture_supported(const TextureDesc&) const { return true; }
    // Whether `t` is bound to a texture slot now (for the probes).
    virtual bool texture_bound(const Texture*) { return false; }
    // A platform program blob (DXBC for D3D11, GXP for sceGxm) and the names behind its slots
    // (may be null for programs that bind nothing by name). Null if the device rejects it.
    virtual std::unique_ptr<Program> create_program(Stage stage, const void* blob, size_t size,
                                                    const ProgramLayout* layout = nullptr) = 0;
    // Optional rigid-only companion vertex program attached to a GPU-skinned VS so draws without
    // a vertex skin palette (slot 0) bypass skinning deformation on unified-shader GPUs (sceGxm).
    virtual void attach_rigid_vertex_program(Program* /*skinned_vs*/, std::unique_ptr<Program> /*rigid_vs*/) {}
    // Only true when alpha is known to be one throughout the current normalized RGBA target viewport.
    virtual bool target_opaque(const Viewport&) const { return false; }
    // Optional approximate sprite lighting. The base program owns the fragment.
    // Consume the temporary texture in the current scene. Null keeps the original passes.
    virtual int sprite_grid_spacing() const { return 0; }
    virtual Program* sprite_grid_program(Program*, Program*, const ProgramLayout&, const BlendState&) { return nullptr; }
    virtual Program* sprite_grid_base_program(Program*, Program*, const ProgramLayout&, const BlendState&) {
        return nullptr;
    }
    virtual std::unique_ptr<Texture> sprite_grid_texture(int, int, const uint8_t*) { return {}; }
    // Content-versioned variant: when version != 0, backends may reuse an already-uploaded transient texture
    // in the current scene without reallocating or copying pixels.
    virtual std::unique_ptr<Texture> sprite_grid_texture_versioned(int w, int h, const uint8_t* pixels,
                                                                   uint64_t /*version*/) {
        return sprite_grid_texture(w, h, pixels);
    }
    // Optional tinted-sample fragment for a compatible built-in sprite's alpha-only replay.
    // Call after drawing the base pass. The base program owns the result. Return null unless
    // the fragment is ready to draw with this vertex program and blend state.
    virtual Program* sprite_alpha_program(Program*, Program*, const ProgramLayout&, const BlendState&) {
        return nullptr;
    }

    // --- state ---
    // color and depth may each be null. Both null: the window's back buffer and its depth.
    virtual void set_render_target(Texture* color, Texture* depth) = 0;
    // Optional access to the back buffer's depth attachment, for passes sharing it with another colour target.
    virtual Texture* backbuffer_depth() { return nullptr; }
    // A sampleable copy of a depth attachment. Valid until the next snapshot, null if unsupported.
    virtual Texture* snapshot_depth(Texture*) { return nullptr; }
    virtual void target_size(int& width, int& height) const = 0;  // of the current target
    virtual void set_viewport(const Viewport& v) = 0;
    virtual void set_scissor(const Viewport& v) = 0;
    // Clears inside the viewport (colour), or all of the depth target.
    virtual void clear(bool color, const float rgba[4], bool depth, float z, bool stencil, uint8_t s) = 0;
    // Hint for tile-based GPUs (sceGxm): depth/stencil contents of `depth` (null: back buffer's) are
    // dead after the current pass (e.g. at present() or release_temporary()) so the next scene on it
    // does not force-load stale depth/stencil tiles. Backends that always keep depth/stencil ignore it.
    virtual void discard_depth_stencil(Texture* /*depth*/) {}
    // Hint for tile-based GPUs (sceGxm): depth contents of `depth` (null: back buffer's) must be stored
    // to memory at the end of its scene because a later pass will sample or reload it across a target switch.
    virtual void retain_depth(Texture* /*depth*/) {}
    // Monotonic counter incremented by tile-based backends (sceGxm) whenever an ended non-storing scene
    // discards live stencil contents on a surface, so stencil-caching renderers (e.g. SpriteMask) can
    // invalidate cached bits and re-materialize cleanly.
    virtual uint64_t stencil_discard_epoch() const { return 0; }
    // Constants for one slot (constant buffer register), copied at the call.
    virtual void set_constants(Stage stage, int slot, const void* data, size_t size) = 0;
    // Versioned variant of set_constants: when content_version != 0, it uniquely identifies the
    // immutable (data, size) snapshot across the process lifetime, allowing backends to skip byte
    // comparison when that exact version is already bound in (stage, slot).
    virtual void set_constants_versioned(Stage stage, int slot, const void* data, size_t size,
                                         uint64_t content_version) {
        (void)content_version;
        set_constants(stage, slot, data, size);
    }
    // Zero-copy borrowed variant of set_constants_versioned: caller guarantees `data` remains
    // immutable until the immediately following draw() / draw_checked() / draw_indexed_ranges()
    // returns (e.g. a PassDrawPlan's StageCB buffer). Backends that pack constants during draw()
    // (sceGxm) may read directly from `data` without copying into an intermediate shadow buffer.
    struct BorrowedCB {
        const void* data = nullptr;
        size_t size = 0;
        uint64_t version = 0;
        Stage stage = Stage::Vertex;
        int slot = 0;
    };
    struct BoundTexture {
        Texture* tex = nullptr;
        Sampler sampler{};
        Stage stage = Stage::Fragment;
        int16_t tex_slot = -1;
        int16_t smp_slot = -1;
    };
    virtual void set_constants_borrowed(Stage stage, int slot, const void* data, size_t size,
                                        uint64_t content_version) {
        set_constants_versioned(stage, slot, data, size, content_version);
    }
    virtual void set_constants_borrowed_batch(const BorrowedCB* cbs, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            set_constants_borrowed(cbs[i].stage, cbs[i].slot, cbs[i].data, cbs[i].size, cbs[i].version);
        }
    }
    virtual void set_texture(Stage stage, int slot, Texture* t) = 0;
    virtual void set_sampler(Stage stage, int slot, const Sampler& s) = 0;
    virtual void set_texture_and_sampler(Stage stage, int tex_slot, Texture* t, int smp_slot, const Sampler& s) {
        set_texture(stage, tex_slot, t);
        if (smp_slot >= 0) set_sampler(stage, smp_slot, s);
    }
    virtual void set_textures_and_samplers_batch(const BoundTexture* items, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            set_texture_and_sampler(items[i].stage, items[i].tex_slot, items[i].tex, items[i].smp_slot, items[i].sampler);
        }
    }
    virtual void draw(const DrawCall& call) = 0;
    // Submits `range_count` indexed draw ranges sharing `call`'s programs, pipeline state, constants,
    // textures, samplers, vertex streams, index buffer, index format, topology, and base_vertex.
    // Backends bind all state once for the first non-empty range and emit each subsequent range directly.
    // Returns true iff at least one non-empty range was submitted and every non-empty range succeeded.
    virtual bool draw_indexed_ranges(const DrawCall& call, const DrawIndexRange* ranges, size_t range_count) {
        if (!ranges || !range_count) return false;
        DrawCall c = call;
        bool any = false;
        bool all_ok = true;
        for (size_t i = 0; i < range_count; ++i) {
            if (!ranges[i].index_count) continue;
            c.first_index = ranges[i].first_index;
            c.index_count = ranges[i].index_count;
            any = true;
            if (!draw_checked(c)) all_ok = false;
        }
        return any && all_ok;
    }
    // Submits a draw and returns true iff the backend actually issued it (false when the backend rejects
    // the draw early, e.g. GXM shader patching failure or D3D11 input-layout failure).
    virtual bool draw_checked(const DrawCall& call) {
        draw(call);
        return true;
    }

    // --- frame ---
    virtual void backbuffer_size(int& width, int& height) const = 0;
    // Resizes the back buffer (and its depth) and the window's client area with it, without
    // showing or activating the window. The back buffer's contents are undefined afterwards.
    virtual void resize(int width, int height) = 0;
    // Presents the back buffer; vsync 0 = immediate, n = every n-th vblank.
    virtual void present(int vsync) = 0;
    // Seconds the last present() only waited, which the renderer leaves out of the frame's work time (frames.tsv
    // work_ms); reading it clears it. 0 where a present's time is the frame's own (Windows, the Vita). The Linux
    // D3D11 device's present waits for DXVK's frame latency, i.e. for the GPU (on lavapipe, the CPU rendering).
    virtual double take_present_wait_seconds() { return 0; }
    // Pumps window messages. False once the window was closed.
    virtual bool pump_events() = 0;
    // Reads a rectangle of a colour texture (null: the back buffer) as RGBA8, rows in memory
    // order (row 0 first). False if the format can't be read.
    virtual bool read_pixels(Texture* t, int x, int y, int width, int height, std::vector<uint8_t>& rgba) = 0;
    // Copies one texture's whole mip 0 into another of the same size and format.
    virtual void copy_texture(Texture* src, Texture* dst) = 0;
    // GrabPass: copies the back buffer as drawn so far into `dst` (RGBA8, the back buffer's size), between draws of
    // a frame. False where the device can't (sceGxm: the scene in progress isn't in memory until it ends; grabs
    // there leave the grab texture unset).
    virtual bool copy_backbuffer(Texture* /*dst*/) { return false; }
    // Whether copy_texture can copy a render target mid-frame, as GrabPass needs (sceGxm: no, as above).
    virtual bool grabs() const { return false; }
    // Whether HDR cameras draw into half-float targets (Camera.allowHDR). sceGxm: no; its cameras keep 8-bit targets,
    // half the bandwidth, as the Vita's post-processing is off.
    virtual bool hdr_targets() const { return false; }

    // --- opt-in GPU timestamp profiling (RADICAL_GPU_PROFILE=1; D3D11 timestamp queries) ---
    // Scopes run between gpu_frame_begin and gpu_frame_end and resolve asynchronously a few frames later.
    enum class GpuStage : uint8_t {
        Frame = 0,     // whole render frame (first camera through final resolve, before present)
        SceneDraw,     // camera clears, draw_items, scene components, render_object hooks
        PostProcess,   // image-effect chain (OnRenderImage)
        HdrCopy,       // HDR/temporary copies & blits (copy_screen_into, target<->temp blits)
        UiCanvas,      // ScreenSpaceOverlay canvases
        FinalResolve,  // final resolve blit to back buffer (screen_accum or HDR screen temp)
        Count
    };
    struct GpuFrameTiming {
        int frame = -1;
        float stage_ms[int(GpuStage::Count)] = {};
        uint32_t draws = 0;
        uint32_t rt_switches = 0;
        uint32_t state_changes = 0;
        uint32_t texture_binds = 0;
        uint32_t cb_uploads = 0;
        uint32_t copies = 0;
    };
    virtual bool gpu_profiling() const { return false; }
    // True when stage_ms[] measures submitting-thread CPU time rather than hardware GPU timestamps (e.g. sceGxm).
    virtual bool gpu_timings_are_cpu_submit() const { return false; }
    virtual void gpu_frame_begin(int /*frame*/) {}
    virtual void gpu_stage_begin(GpuStage /*stage*/) {}
    virtual void gpu_stage_end(GpuStage /*stage*/) {}
    virtual void gpu_set_pass_label(const char* /*label*/) {}
    virtual void gpu_frame_end() {}
    virtual void gpu_collect_timings(std::vector<GpuFrameTiming>& /*out*/, bool /*flush*/ = false) {}
    virtual uint64_t gpu_ring_skipped() const { return 0; }
    // RADICAL_GPU_COST=1 (gfx/gpu_cost.h): hands every frame still waiting for its counts to gpu_cost, waiting for
    // the GPU if it must. Called at the end of the run.
    virtual void gpu_cost_flush() {}
};

// RAII bracket for a Device::GpuStage; zero cost when GPU profiling is off.
struct ScopedGpuStage {
    Device* dev = nullptr;
    Device::GpuStage stage = Device::GpuStage::Frame;
    ScopedGpuStage(Device* d, Device::GpuStage s) : dev(d && d->gpu_profiling() ? d : nullptr), stage(s) {
        if (dev) dev->gpu_stage_begin(stage);
    }
    ~ScopedGpuStage() {
        if (dev) dev->gpu_stage_end(stage);
    }
    ScopedGpuStage(const ScopedGpuStage&) = delete;
    ScopedGpuStage& operator=(const ScopedGpuStage&) = delete;
};

// What the backend did, for the stats log. Backends keep these up to date.
struct Counters {
    uint64_t draws = 0;            // draw() calls that reached the GPU API
    uint64_t buffers_created = 0;  // create_buffer() calls that made a buffer
    uint64_t buffer_writes = 0;    // update_buffer() and write_buffer() calls
    uint64_t buffer_write_bytes = 0;
    int64_t buffers_live[2] = {0, 0};      // by BufferKind
    int64_t buffer_bytes_live[2] = {0, 0}; // by BufferKind, as allocated on the device
    uint64_t rt_switches = 0;      // OMSetRenderTargets / render-target binds
    uint64_t state_changes = 0;    // actual D3D/GPU *Set* state calls issued (after state caching)
    uint64_t texture_binds = 0;    // actual SRV texture bind calls issued
    uint64_t cb_uploads = 0;       // actual constant-buffer Map/Unmap uploads issued
    uint64_t copies = 0;           // copy_texture and copy_backbuffer calls
    uint64_t texture_renames = 0;       // uploads to a texture draws in flight read, given fresh memory instead of a wait
    uint64_t texture_rename_waits = 0;  // such uploads that waited for the GPU instead (gxm::may_rename_upload said no)
};
Counters& counters();

// SystemInfo.graphicsUVStartsAtTop: texture v = 0 is the top row of a render target. True on every backend: Direct3D
// 11 natively, and the GXM backend draws in the same convention (Radical's projections and the Vita's Cg programs
// follow Direct3D's, with GXM's viewport flipping y to match), so shaders built for Direct3D sample targets alike.
constexpr bool kUVStartsAtTop = true;

// The device, created with its window on first use. Null if no device could be made.
Device* device();
// The window's client size the device was created with.
void set_window_size(int width, int height);
void set_window_title(const char* title);
// The device if it was created already; never creates it.
Device* existing_device();
// For the probes: the next n create_texture calls fail as if the device had no memory for them
// (every backend checks take_injected_texture_failure() first). 0 turns it off.
void inject_texture_failures(int n);
bool take_injected_texture_failure();
// For the probes, on a backend whose memory can't be filled on purpose (D3D11): while on, create_texture fails for a
// fast_memory_only texture as if the fast memory were full, and a texture made without it counts as in the slower
// memory (texture_in_fast_memory false), as sceGxm's LPDDR spill does.
void simulate_fast_memory_full(bool full);
bool fast_memory_full_simulated();
// For the probes: the next n update_buffer calls fail (as if mapping or replacement allocation
// failed). 0 turns it off.
void inject_buffer_update_failures(int n);
bool take_injected_buffer_update_failure();
// Test-only: when true, D3D11 Device::grabs() reports false so PC tests can exercise no-copy (GXM-style) paths.
extern bool g_grabs_disabled_for_test;
// Memory pressure. When a backend can't get device memory for a texture or render target (an
// injected failure counts), it asks the reclaim handler for `bytes` before it gives up or falls
// back to slower memory (sceGxm: LPDDR), and tries again while the handler gives something back.
// The handler frees what may go of what it holds (the texture pack's page cache: pages no pending
// draw needs, after the GPU is done with them, never breaking the work in progress) and returns the
// bytes that came back. It isn't called from inside itself. One handler; null removes it.
using ReclaimHandler = std::function<size_t(size_t bytes)>;
void set_reclaim_handler(ReclaimHandler handler);
// Secondary reclaim handlers invoked in priority order under device-memory pressure before
// spilling to slower memory (sceGxm: LPDDR):
//   1. prewarm reclaim: drops never-drawn prewarmed textures (zero GPU wait, zero re-upload risk);
//   2. temp RT reclaim: drops idle pooled temporary render targets;
//   3. main reclaim (`set_reclaim_handler`): evicts texture-pack pages;
//   4. cold texture reclaim: LRU-evicts idle, GPU-finished, reloadable non-readable Texture2Ds.
void set_prewarm_reclaim_handler(ReclaimHandler handler);
void set_temp_rt_reclaim_handler(ReclaimHandler handler);
void set_cold_texture_reclaim_handler(ReclaimHandler handler);
// Aggressiveness level for `reclaim_memory`:
//   - SoftProactive: zero-reupload-risk headroom reclaim (only never-drawn prewarmed textures and
//     genuinely idle pooled temporary RTs). Never evicts already-drawn textures (texture-pack
//     pages or cold-LRU Texture2Ds) and never stalls on the GPU.
//   - HardProactive: emergency headroom reclaim when kernel free memory would drop below a tight
//     emergency floor. Runs all handlers (including texture-pack pages and cold-LRU textures)
//     while still preserving recently active per-frame pooled temporary RTs.
//   - Oom: last-resort reclaim after an allocation failed. Runs all handlers, including
//     same-frame idle pooled temporary RTs.
enum class ReclaimMode : uint8_t {
    SoftProactive,
    HardProactive,
    Oom,
};
// For backends: what the handlers gave back (0 without any, or from inside one).
size_t reclaim_memory(size_t bytes, ReclaimMode mode = ReclaimMode::Oom);
inline size_t reclaim_memory(size_t bytes, bool proactive) {
    return reclaim_memory(bytes, proactive ? ReclaimMode::SoftProactive : ReclaimMode::Oom);
}
// True while SoftProactive or HardProactive reclaim is active (used by pooled-RT reclaim to
// preserve recently active per-frame targets while allowing OOM reclaim to drop them immediately).
bool reclaiming_proactively();
// RADICAL_WINDOW: "normal" (shown and activated), "noactivate" (shown behind other windows,
// never focused) or "hidden" (never shown; rendering and readback still work). Always "normal"
// on the Vita, whose display is always shown.
const char* window_mode();
// The native window (an HWND on Windows); null before the device exists.
void* native_window();
// Window messages reach the hook before the device's own handling. It returns true when it
// handled the message, with the window procedure's result in *result.
using WindowHook = bool (*)(void* window, uint32_t message, uintptr_t wparam, intptr_t lparam, intptr_t* result);
void set_window_hook(WindowHook hook);

}  // namespace radical::gfx
