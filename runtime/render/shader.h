// Shaders as Unity 6 serializes them, ready to draw with.
//
// A Shader object holds m_ParsedForm (properties, subshaders, passes with their state and,
// per stage, the list of compiled subprograms with their keyword sets) and, per graphics
// platform, an LZ4-compressed blob. The blob is a table of entries; each subprogram names two:
// the program itself (a header, its keywords, the platform code: DXBC at offset 38 for D3D11)
// and its parameters (constant buffers with their members, texture/buffer/sampler bindings).
// Members and bindings shared by every variant of a stage are stored once, in the stage's
// m_CommonParameters, and are merged in here, the way Unity's loader does.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/heap_bytes.h"
#include "gfx/device.h"
#include "render/program_source.h"
#include "serialize/object_handle.h"
#include "core/mutex.h"

namespace radical::serialize {
class AssetDatabase;
struct Value;
}  // namespace radical::serialize

#include <unordered_set>

namespace radical::serialize {
class SerializedFile;
}  // namespace radical::serialize

namespace radical::render {

struct CBParam {
    int32_t prop = -1;  // property id of the name
    std::string name;
    int offset = 0;     // bytes from the start of the buffer
    int type = 0;       // ShaderParamType: 0 float, 1 int, 2 bool, 3 half, 4 short, 5 uint
    int rows = 1;       // vector: components; matrix: rows
    int columns = 1;
    bool matrix = false;
    bool row_major = false;  // matrix: one register per row (HLSL row_major) rather than per column
    int array_size = 0;  // 0: not an array
    // Lazily classified by renderer.cpp once per ProgramVariant for O(1) constant-buffer packing.
    mutable uint8_t builtin_kind = 0;
    mutable uint8_t derived_kind = 0;
    mutable uint8_t fast_pack = 0;
    mutable uint8_t light_kind = 0;  // a light uniform renderer.cpp writes in lit passes (0: none)  // 0: general, 1..4: float1..4, 5: mat4 col-major, 6: mat4 row-major
    mutable int32_t derived_base = -1;
};

// A vector parameter's width in `rows`: Unity writes a vector as rows = n, columns = 1 in some programs and as
// rows = 1, columns = n in others (a fragment program's float4 colours, for one), and everything that sends
// constants reads `rows`. Matrices are left alone. Applied as programs load.
void normalize_vector_param(CBParam& cp);

// How HLSL packs a parameter into a constant buffer: each element (of an array; one for a plain value) takes
// `registers` 16-byte registers, of which the shader reads the first `width` components. A vector is one register of
// its width; a column_major matrix one register per column of `rows` components, a row_major one one per row of
// `columns`. Only the last register of the last element may be followed, in that register, by the next parameter.
void param_shape(const CBParam& cp, int& registers, int& width);
// The bytes from the parameter's offset to the end of its last component.
int param_bytes(const CBParam& cp);
// Writes `elements` values of `cp` into a constant buffer at `dst` (room bytes) as HLSL packed it: each value 4
// floats for a vector or 16 for a matrix, column-major as Unity keeps a Matrix4x4 (src[column * 4 + row]); integer
// types as integer bits. Only the components the shader declares are written, so nothing spills into a neighbour.
void pack_param(const CBParam& cp, const float* src, size_t elements, uint8_t* dst, size_t room);

struct CBLayout {
    int32_t prop = -1;
    std::string name;
    int slot = -1;
    int size = 0;
    std::vector<CBParam> params;
};

struct TexBinding {
    int32_t prop = -1;
    std::string name;
    int slot = 0;
    int sampler_slot = -1;  // the sampler register that goes with it, -1 for none
    int dim = 2;
};

struct InlineSampler {
    int slot = 0;
    uint32_t flags = 0;  // filter in bits 0-1, wrap u/v/w in 2-3, 4-5, 6-7
};

struct ShaderBlob;
struct StageCommonParams;

struct ProgramVariant {
    std::vector<uint16_t> keywords;  // indices into ShaderData::keyword_names
    int gpu_program_type = 0;
    std::shared_ptr<gfx::Program> program;  // shared: a probe's synthetic shader may reuse a game's programs
    std::vector<CBLayout> cbs;
    std::vector<TexBinding> textures;
    std::vector<InlineSampler> samplers;
    // Vertex programs: the position reaches the rest of the program only as
    // mul(unity_ObjectToWorld, float4(position, 1)), in the form render/dxbc_scan.h describes, so
    // vertices may be moved to world space before the draw (the batcher's CPU transform).
    bool canonical_object_transform = false;
    // Same as canonical_object_transform, preceded by UnityFlipSprite(position.xy * _Flip.xy).
    // Safe for CPU-transform batching whenever _Flip is bound to (1, 1) (e.g. plain SpriteRenderer draws).
    bool canonical_object_transform_with_flip = false;
    // Same as canonical_object_transform[_with_flip] applied to glstate_matrix_mvp / unity_MatrixMVP
    // instead of unity_ObjectToWorld (Unity 5.x-origin sprite shaders). Safe for SpriteRenderer extended
    // CPU-transform batching (drawn with identity world so MVP == VP) when no other object matrix is read.
    bool canonical_mvp_transform = false;
    bool canonical_mvp_transform_with_flip = false;
    // Component evaluation order (c0, c1, c2) of the four matrix instructions (default y, x, z).
    uint8_t canonical_transform_order[3] = {1, 0, 2};
    // SHA-256 of the game's own program bytes (DXBC), whatever the device runs: how a texture pack
    // names the passes its game port declares (render/texture_pack_manifest.h).
    uint8_t sha256[32] = {};
    // The digest of the Cg program GXM runs for it (render/program_source.h, cg_program_digest),
    // computed on every target; has_cg is false for a shader pass with no Cg port.
    uint8_t cg_sha256[32] = {};
    bool has_cg = false;
    // What its Cg program was chosen and compiled by: the shader, pass, stage and keyword names, the layout, and the
    // registry's program for its own keywords (null: none). A pair whose stages' own programs differ runs another
    // program for one stage (pair_programs); the programs and digests made for that are kept here, by Cg program.
    ProgramKey key;
    gfx::ProgramLayout layout;
    const CgProgram* cg = nullptr;
    struct CgAlternate {
        std::shared_ptr<gfx::Program> program;
        uint8_t cg_sha256[32] = {};
        bool has_cg = false;
    };
    using CgAlternateKey = std::pair<const CgProgram*, std::vector<std::string>>;
    mutable std::map<CgAlternateKey, CgAlternate> cg_alternates;
    // On a vertex variant: the Cg program it runs with each fragment variant of the same pass (pair_programs).
    mutable std::map<const ProgramVariant*, const CgProgram*> cg_pairs;
    // On a vertex variant: the fragment variants it was drawn with that no Cg program covers, each logged once
    // (pair_programs): per pair, so a second fragment variant with the same vertex variant is reported too.
    mutable std::set<const ProgramVariant*> reported_no_cg;

    // Deferred materialization state: load_shader() records only keyword sets and blob indices, deferring
    // parameter parsing, DXBC reflection/hashing/scanning, and device shader creation until scene-load warm-up
    // (or first selection for dynamically created/modified materials).
    struct Deferred {
        std::shared_ptr<const ShaderBlob> blob;
        std::shared_ptr<const StageCommonParams> common;
        int32_t blob_index = -1;
        int32_t param_blob_index = -1;
        bool inline_params = false;  // Unity 2020: parameters follow the code in the same entry
        gfx::Stage stage = gfx::Stage::Vertex;
        std::string shader;
        int pass = 0;
        std::vector<std::string> keyword_names;
        bool pass_straight_alpha = false;
        bool pass_is_prepass_final = false;
    };
    mutable std::shared_ptr<const Deferred> deferred;
    // Main-thread only (shader load, scene warm-up, rendering, and probes). True for synthetic test variants.
    mutable bool materialized = true;
    // Set once by renderer.cpp when CBParam cached metadata (builtin_kind/derived_kind/fast_pack) is ready.
    mutable bool param_meta_ready = false;
    // Which of Unity's light inputs the program reads (pass_binding.cpp, with the param meta): 1 a light's uniforms
    // (_LightColor0, _WorldSpaceLightPos0, unity_WorldToLight, unity_4Light*, unity_LightColor), 2 the ambient SH
    // (unity_SH*), 4 _LightTexture0 / _LightTextureB0 / _ShadowMapTexture. Per-frame ambient colours
    // (unity_Ambient*, glstate_lightmodel_ambient) are bound unconditionally via Builtins.
    mutable uint8_t light_reads = 0;
};

// Materializes a lazily-loaded ProgramVariant (parameters, DXBC reflection/digest/batchability, and device program).
// Called automatically by select_variant() and pair_programs(); probes reading variants directly call it too.
// When `force_dxbc` is true, DXBC digest/reflection is computed even on Vita when no matrix or texture pack needs it.
void ensure_variant_ready(const ProgramVariant& v, bool force_dxbc = false);

// The device programs, and the digests of the Cg programs GXM runs, of a vertex and a fragment variant of one pass
// drawn together (vs_cg/ps_cg null: no Cg program). Vertex and fragment come from one Cg program, the registry's for
// the keywords of both variants together: a stage-specific keyword (one only the fragment variants have, say) can
// choose a program for one stage's keywords that the other's don't, and the two stages of different programs needn't
// agree on what passes between them. When both stages' own programs are the same one, these are the variants' own.
struct PairPrograms {
    gfx::Program* vs = nullptr;
    gfx::Program* ps = nullptr;
    const uint8_t* vs_cg = nullptr;
    const uint8_t* ps_cg = nullptr;
    const CgProgram* cg = nullptr;
};
PairPrograms pair_programs(const ProgramVariant& vs, const ProgramVariant& ps, bool spot_cookie = false);
// Built-in sprite-grid vertex variant (RADICAL_SPRITE_GRID): computes non-dependent grid UV and base lighting in VS.
gfx::Program* sprite_grid_vertex_program(const ProgramVariant& vs, const ProgramVariant& ps);

// What select_variant chose for a set of material keywords, while the global keywords stay as they were (indices into
// the variants, so a copied StageProgram's cache stays right).
struct VariantCache {
    platform::Mutex lock;
    uint64_t generation = 0;
    std::unordered_map<std::string, int> chosen;
    // Lock-free fast path for the common case of a material with no local keywords.
    std::atomic<uint64_t> empty_gen{~uint64_t(0)};
    std::atomic<int> empty_choice{-2};
};

struct StageProgram {
    struct LazyTable;
    std::vector<ProgramVariant> variants;
    std::shared_ptr<VariantCache> cache = std::make_shared<VariantCache>();
    // When non-null (Vita lazy descriptor path and unit tests), subprogram descriptors are kept in compact
    // raw serialized bytes and only the selected variants are materialized into ProgramVariant structs.
    std::shared_ptr<LazyTable> lazy;
    bool empty() const;
};

// A pass state value: a constant, or a property of the material ("[_SrcBlend]").
struct StateValue {
    float value = 0;
    int32_t prop = -1;
};

struct StencilOpState {
    StateValue comp{0}, pass{0}, fail{0}, zfail{0};
};

// Which of a pass's stencil values one face uses: the face's own (CompFront, PassBack, ...) when it names a property
// or differs from what an unset face holds (`unset`: Always (8) or Disabled (0) for the compare, Keep (0) for the
// operations), else the common one (Comp, Pass, ...). Unity serializes a face it wasn't given as that unset value (or
// 0 when omitted), so a shader with only "Comp [_StencilComp]" (UI/Default) compares with the material's _StencilComp,
// not Always.
inline const StateValue& stencil_face_value(const StateValue& face, const StateValue& common, float unset) {
    if (face.prop >= 0) return face;
    if (face.value == unset || (unset == 8.0f && face.value == 0.0f)) return common;
    return face;
}

struct PassState {
    StateValue src{1}, dst{0}, src_alpha{1}, dst_alpha{0}, op{0}, op_alpha{0}, col_mask{15};
    StateValue ztest{4}, zwrite{1}, cull{2}, zclip{1}, offset_factor{0}, offset_units{0};
    bool has_stencil = false;
    StateValue stencil_ref{0}, stencil_read_mask{255}, stencil_write_mask{255};
    StencilOpState stencil_op, stencil_op_front, stencil_op_back;
};

struct ShaderPass {
    std::string name;
    int type = 0;  // 0 normal, 1 UsePass, 2 GrabPass
    std::map<std::string, std::string> tags;
    PassState state;
    StageProgram vs, ps;
    std::string use_name;
    // LightMode tag, classified once (render/lighting.h's light_mode_of): -1 not yet.
    mutable int8_t light_mode = -1;
    // GrabPass: the texture it grabs the target into, which later passes sample by that name. Empty: _GrabTexture,
    // grabbed again for every object; named: grabbed once per frame (per target), for the first object to use it.
    std::string grab_name;
};

struct SubShader {
    std::vector<ShaderPass> passes;
    std::map<std::string, std::string> tags;
    int lod = 0;
    // Cached tag/pass classifications (main-thread lazy init).
    mutable int8_t cutout_render_type = -1;  // -1 unchecked, 0 false, 1 RenderType == TransparentCutout
    mutable int16_t prepass_base_idx = -2;   // -2 unchecked, -1 none, >= 0 pass index
    mutable int16_t prepass_final_idx = -2;  // -2 unchecked, -1 none, >= 0 pass index
    mutable uint32_t prepass_pass_count = 0;
    mutable int16_t shadow_caster_idx = -2;  // -2 unchecked, -1 none, >= 0 pass index
    mutable uint32_t shadow_caster_pass_count = 0;
};

struct ShaderProperty {
    std::string name;
    int32_t prop = -1;
    int type = 0;  // 0 Color, 1 Vector, 2 Float, 3 Range, 4 Texture, 5 Int
    uint32_t flags = 0;  // SerializedPropertyFlag: 128 MainTexture, 256 MainColor (and others)
    float def[4] = {0, 0, 0, 0};
    std::string default_texture;  // "white", "black", "gray", "bump", "red", ""
    int tex_dim = 2;
};

struct ShaderData {
    std::string name;
    std::vector<ShaderProperty> properties;
    // Compact sorted (prop_id, properties index) lookup built after loading `properties`.
    std::vector<std::pair<int32_t, uint32_t>> property_index;
    std::vector<SubShader> subshaders;
    std::vector<std::string> keyword_names;
    // m_KeywordFlags, one per keyword name: bit 0 set for a local keyword (shader_feature_local, multi_compile_local),
    // which only a material enables; a global keyword of the same name doesn't.
    std::vector<uint8_t> keyword_flags;
    // True for Unity 2021.2+ shaders carrying a local keyword space (m_ParsedForm.m_KeywordNames); false for Unity
    // 2020 shaders where keyword_names is synthesized from variant references only.
    bool has_keyword_space = false;
    std::string fallback;
    int render_queue = 2000;  // from the first subshader's "Queue" tag
    bool ok = false;
    // True only when loaded from Unity's shipped built-in resource files ("Resources/unity default resources"
    // or "Resources/unity_builtin_extra"), never from game asset files or synthetic shaders by name alone.
    bool from_unity_builtin_resources = false;
    // The Shader object it was loaded from (none for a shader built from bytes): what first-use traces name.
    serialize::ObjectRef source;

    void build_property_index();
    const ShaderProperty* property(int32_t prop) const;
    // The subshader used to draw (the first one with a usable pass).
    const SubShader* active() const;

private:
    mutable int32_t active_sub_idx_ = -1;
    mutable int32_t active_pass_idx_ = -1;
    mutable uint32_t active_sub_count_ = 0;
};

// The variant with exactly `keywords` (its own keyword set, as a first-use trace records it), made ready: no global
// keyword takes part and nothing close is taken instead. Null when the shader has no such variant or doesn't know a
// keyword.
const ProgramVariant* select_exact_variant(const ShaderData& s, const StageProgram& p,
                                           const std::vector<std::string>& keywords, bool only_if_precompiled = false);

// Materializes the variant of one stage of `pass` (of the active subshader) with exactly `keywords`
// (select_exact_variant), if its program is precompiled (the Vita: never a run-time compile); the first-use list's
// preload. A run of calls for one shader keeps its decompressed blob segment between them until
// release_variant_warm_cache(). A variant no Cg program covers is made too (nothing is compiled for it; its draws
// draw nothing). Whether the variant was made.
bool warm_variant(const ShaderData& s, int pass, gfx::Stage stage, const std::vector<std::string>& keywords);
void release_variant_warm_cache();

// Releases the bounded frame-scoped decompressed shader segment cache (called at end of frame and after warmup).
void release_frame_shader_cache();

// TEST-ONLY diagnostics & limit overrides for the frame-scoped shader segment cache.
struct FrameShaderCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t evictions = 0;
    size_t entries = 0;
    size_t cached_bytes = 0;
    uint64_t prefix_fallbacks = 0;
};
FrameShaderCacheStats frame_shader_cache_stats_for_test();
void reset_frame_shader_cache_stats_for_test();
void set_frame_shader_cache_limits_for_test(size_t max_bytes, size_t max_entries);
void set_frame_shader_cache_c_heap_probe_for_test(int64_t (*probe)(), size_t min_free_bytes);

// Loads a Shader object. Variant device programs and reflection are deferred until warmup_scene_shaders()
// at scene load (or first selection for materials created or re-keyworded dynamically).
std::shared_ptr<ShaderData> load_shader(serialize::AssetDatabase& db, serialize::ObjectHandle h);
// Decodes an already-walked Shader value tree (used for pre-2019.3 flat-blob layouts and unit tests).
std::shared_ptr<ShaderData> load_shader_value(const serialize::TypeTree& tree, const serialize::Value& value);
// Decodes raw serialized Shader bytes directly via compiled FieldTables when the layout uses nested platform blobs.
std::shared_ptr<ShaderData> load_shader_bytes(const serialize::TypeTree& tree, const uint8_t* data, size_t size,
                                              bool big_endian = false);
// Decodes raw serialized Shader bytes keeping D3D11 subprogram descriptors in raw form for lazy per-variant
// selection (used on Vita to avoid eagerly parsing thousands of unused D3D11 subprograms, and directly testable).
std::shared_ptr<ShaderData> load_shader_bytes_lazy(const serialize::TypeTree& tree, const uint8_t* data, size_t size,
                                                   bool big_endian = false);
// True when a Shader TypeTree matches the Unity 2021+ nested layout handled by the compiled FieldTable fast path
// (nested segment arrays, byte-like compressedBlob and m_KeywordFlags, and m_PlayerSubPrograms present).
bool shader_uses_field_table(const serialize::TypeTree& tree);
// True when a Shader TypeTree also matches the compact binary SerializedPlayerSubProgram layout required by
// lazy descriptor parsing.
bool shader_uses_lazy_descriptors(const serialize::TypeTree& tree);

// Runtime toggle for shader prewarm, Vita lazy D3D11 descriptors, and budgeted temporary RT pooling
// (enabled by default; set RADICAL_SHADER_PREWARM_POSTFX=0 for single-install A/B baselines).
bool shader_prewarm_postfx_enabled();

// Registers a Shader asset handle discovered generically from scene components (e.g. PostProcessResources
// referenced by a PostProcessLayer) so warmup_scene_shaders() can prewarm it at scene load.
void register_discovered_shader(serialize::ObjectRef ref);
// Purges pending shader warmup entries, discovery dedup keys, and Shader.Find file index entries backed
// by SerializedFiles about to be closed (e.g. AssetBundle.Unload(true) or retired bundle reclamation).
void purge_shader_warmup_files(const std::unordered_set<const serialize::SerializedFile*>& closed);
void purge_shader_file_index(const std::unordered_set<const serialize::SerializedFile*>& closed);
// TEST-ONLY: number of pending discovered shader refs awaiting warmup.
size_t pending_discovered_shader_count_for_test();
// Notes that the current scene contains a PostProcessLayer (used to pre-allocate the pooled post-FX RT).
void note_scene_has_postprocess_layer();

// Materializes and pairs the active shader variants for every live Material (plus discovered PostProcessResources
// and Resources-backed shaders), then releases any transient decompressed shader blob caches so uncompressed
// blobs are not retained in memory.
void warmup_scene_shaders();

// Choose the fewest missing and unwanted keywords combined. At equal distance,
// prefer more enabled keywords, then default keywords and serialized order.
const ProgramVariant* select_variant(const ShaderData& s, const StageProgram& p, const std::vector<std::string>& keywords);

// Materializes every D3D11 subprogram descriptor of a lazily-loaded StageProgram into `p.variants`
// (used by diagnostic/probe tools that enumerate every variant of a shader).
void expand_lazy_variants(const ShaderData& s, const StageProgram& p);

class Material;
// Read-only C-heap accounting for stats.cpp (only invoked inside log_memory()).
struct ShaderMemoryStats {
    HeapBytes shader_data;       // ShaderData + subshaders + passes + variants + lazy tables + blobs
    HeapBytes material_caches;   // Material::PassCaches + PassDrawPlan + LitPasses + LegacyPrepass + MultiPass + Lightmap + Blit
    HeapBytes frame_cache;       // FrameSegmentCache decompressed segments
    size_t shader_data_count = 0;
    size_t material_cache_count = 0;
};
void add_shader_data_memory(const ShaderData* sd, std::unordered_set<const void*>& seen_shared, HeapBytes& out);
HeapBytes frame_shader_cache_memory();
void add_material_pass_cache_memory(const Material* m, std::unordered_set<const void*>& seen_shared, HeapBytes& out);

}  // namespace radical::render
