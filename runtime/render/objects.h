// The render-side native objects: Texture, Texture2D, RenderTexture, Mesh, Shader, Material,
// and MaterialPropertyBlock (not a UnityEngine.Object: managed code holds its pointer in m_Ptr).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "render/properties.h"
#include "render/shader.h"
#include "serialize/asset_db.h"

namespace radical::render {

class Texture : public Object {
public:
    using Object::Object;
    int width = 0;
    int height = 0;
    int mip_count = 1;
    int32_t graphics_format = 8;  // GraphicsFormat
    int filter = 1;               // FilterMode: 0 Point, 1 Bilinear, 2 Trilinear
    int wrap_u = 0, wrap_v = 0;   // TextureWrapMode
    int aniso = 1;
    float mip_bias = 0;
    // The device texture to sample, made or updated on demand. Null if there is none.
    virtual gfx::Texture* gpu() = 0;
    gfx::Sampler sampler() const;
};

class Texture2D : public Texture {
public:
    Texture2D() : Texture(ClassID::Texture2D) {}
    ~Texture2D() override;
    int32_t texture_format = 4;  // TextureFormat
    bool readable = true;
    // CPU copy, RGBA8 rows bottom first (Unity's row order) for run-time textures; the decoded
    // device data for loaded ones until uploaded.
    std::vector<uint8_t> pixels;
    gfx::Format pixel_format = gfx::Format::RGBA8;
    bool pixels_have_mips = false;  // loaded data: every mip; run-time pixels: mip 0 only
    bool dirty = true;
    std::unique_ptr<gfx::Texture> tex;
    // A texture from a serialized file: its pixels are read on first use.
    serialize::ObjectHandle source;
    bool source_loaded = false;

    gfx::Texture* gpu() override;
    // Resizes the CPU copy to w x h RGBA8 (mips as asked), filled with `fill`.
    void reinitialize(int w, int h, bool mips, uint32_t fill_rgba);
    // Decodes PNG or JPEG bytes into the texture. False if they don't decode.
    bool load_image(const uint8_t* data, size_t size, bool mark_non_readable);
    void apply(bool update_mips, bool make_non_readable);
    void load_source();
};

class RenderTexture : public Texture {
public:
    RenderTexture() : Texture(ClassID::RenderTexture) {}
    ~RenderTexture() override;
    int32_t color_format = 8;   // GraphicsFormat, None for depth-only
    int32_t depth_format = 0;   // GraphicsFormat of the depth/stencil buffer, None for none
    int32_t stencil_format = 0;
    int msaa = 1;
    int volume_depth = 1;
    int dimension = 2;          // TextureDimension
    bool use_mipmap = false;
    bool auto_generate_mips = true;
    bool srgb = false;
    int shadow_sampling = 2;    // ShadowSamplingMode.None
    uint32_t creation_flags = 0;
    int vr_usage = 0;
    int memoryless = 0;
    bool temporary = false;
    bool temporary_in_use = false;
    int temporary_last_used = 0;  // frame
    std::unique_ptr<gfx::Texture> color;
    std::unique_ptr<gfx::Texture> depth;

    bool created() const { return color || depth; }
    bool create();  // (re)creates the device textures if missing or the size/format changed
    void release();
    gfx::Texture* gpu() override;
};

class Mesh : public Object {
public:
    Mesh() : Object(ClassID::Mesh) {}
    struct Channel {
        bool present = false;
        gfx::AttribFormat format = gfx::AttribFormat::Float32;
        int dim = 0;
        std::vector<uint8_t> data;  // vertex_count elements of format x dim
    };
    // UnityEngine.Rendering.VertexAttribute order: Position, Normal, Tangent, Color,
    // TexCoord0..7, BlendWeight, BlendIndices.
    Channel channels[14];
    int vertex_count = 0;
    struct SubMesh {
        int topology = 0;  // MeshTopology
        std::vector<uint32_t> indices;
        int32_t base_vertex = 0;
        Vector3 center{0, 0, 0}, extents{0, 0, 0};
        // Where the submesh's triangles sit in the device index buffer (after upload).
        uint32_t first_index = 0;
        uint32_t index_count = 0;
    };
    std::vector<SubMesh> submeshes;
    Vector3 center{0, 0, 0}, extents{0, 0, 0};  // bounds
    bool dynamic = false;
    bool readable = true;
    serialize::ObjectHandle source;

    // Device buffers, rebuilt when the mesh changed.
    std::unique_ptr<gfx::Buffer> vb, ib;
    std::vector<gfx::VertexAttrib> attribs;
    uint32_t stride = 0;
    bool index32 = false;
    bool vertices_dirty = true, indices_dirty = true;

    void set_channel(int channel, gfx::AttribFormat format, int dim, const uint8_t* data, int count);
    void set_indices(int submesh, int topology, const uint32_t* idx, int count, bool calc_bounds, int base_vertex);
    void recalculate_bounds();
    void recalculate_normals();
    void clear(bool keep_layout);
    bool upload();  // makes the device buffers current; false if the mesh has nothing to draw
    // Heap bytes of this mesh: the object and every allocation it owns (not device buffers).
    HeapBytes native_bytes() const;
};

class Shader : public Object {
public:
    Shader() : Object(ClassID::Shader) {}
    std::shared_ptr<ShaderData> data;
    int maximum_lod = -1;
};

class Material : public Object {
public:
    Material() : Object(ClassID::Material) {}
    ~Material() override;
    Shader* shader = nullptr;
    PropertySheet props;
    std::vector<std::string> keywords;
    int render_queue = -1;  // -1: the shader's
    // Fills properties the material doesn't have yet with the shader's defaults.
    void apply_shader_defaults();
    int queue() const;
};

struct MaterialPropertyBlock {
    PropertySheet props;
};

// Live native textures and materials, to clear references when one goes away.
void forget_texture(Texture* t);

// Managed classes of the render wrappers (UnityEngine.Texture2D, ...), found on first use.
struct RenderClasses {
    Il2CppClass* texture2d = nullptr;
    Il2CppClass* render_texture = nullptr;
    Il2CppClass* mesh = nullptr;
    Il2CppClass* shader = nullptr;
    Il2CppClass* material = nullptr;
};
const RenderClasses& render_classes();

}  // namespace radical::render
