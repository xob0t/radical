// Platform-independent GXP shader cache format, keys, validation, and AOT compile-job bundle.
//
// Shared by the Vita runtime (shader_compiler.cpp, device_gxm.cpp), the Vita probe host's batch
// pre-compiler (hosts/vita/main.cpp), and the PC host's job enumerator (--export-cg-jobs), so
// build-time pre-compiled GXP blobs use the exact same keys, options, and validation as the console.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "gfx/device.h"

namespace radical::gfx::gxm {

// The cache file's layout version. Raise it when the file layout, the key or the meaning of an
// entry changes; old entries then miss and are compiled again.
constexpr uint32_t kCacheSchema = 2;
constexpr char kCacheMagic[4] = {'R', 'G', 'X', 'C'};

// Compile options fixed across both runtime and AOT pre-compilation; matches render::kCgCompileOptions.
constexpr int kCompileUseFx = 1;
constexpr int kCompileOptimizationLevel = 3;
constexpr int kCompileFastmath = 0;       // keep IEEE results where the batcher relies on them
constexpr int kCompileFastprecision = 0;
constexpr int kCompileFastint = 0;
constexpr int kCompileWarningLevel = 1;
constexpr const char* kCompileEntry = "main";

// Internal clear programs compiled by GxmDevice::make_internal_programs(); included in AOT job
// bundles so a game with pre-compiled shaders needs zero runtime compiles and never loads SceShaccCg.
extern const char* const kClearVertexCg;
extern const char* const kClearFragmentCg;

// Internal Legacy Deferred lighting resolve & shadow caster programs (render/legacy_prepass.cpp,
// render/legacy_shadow.cpp) for PS Vita sceGxm. Exported in AOT job bundles when a game uses PrePass.
extern const char* const kLegacyPrepassVertexCg;
extern const char* const kLegacyPrepassFragmentCg;
extern const char* const kLegacyPrepassCopyFragmentCg;
extern const char* const kLegacyPrepassUnshadowedFragmentCg;
extern const char* const kLegacyShadowCasterVertexCg;
extern const char* const kLegacyShadowDepthFragmentCg;
extern const char* const kLegacyShadowCutoutVertexCg;
extern const char* const kLegacyShadowCutoutFragmentCg;

std::string compile_options_text();
uint64_t cache_key(Stage stage, const std::string& source, const std::vector<std::string>& defines);
std::string cache_filename(uint64_t key);

// Wraps a validated GXP blob in an RGXC cache entry (magic, schema, key, identity, size, FNV-1a, payload).
std::vector<uint8_t> wrap_entry(uint64_t key, const std::string& identity, const std::vector<uint8_t>& gxp);

// Unwraps and validates an RGXC cache entry. Always verifies magic, schema, key, checksum, and
// validate_gxp(). When `check_identity` is true and `identity` is non-empty, also requires the
// entry's compiler identity to match `identity` (used for the writable runtime cache; skipped for
// build-time pre-compiled VPK entries whose module mtime/path differs from the console's).
bool unwrap_entry(const std::vector<uint8_t>& file, uint64_t key, const std::string& identity, bool check_identity,
                  std::vector<uint8_t>& gxp, std::string& why);

// Checks a GXP blob before GXM sees it: the magic, the header's size against the blob, and that
// every section the header points at (parameters and their names, varyings, code, literals,
// constant buffers, containers, samplers) lies inside it. False with a reason if not.
bool validate_gxp(const uint8_t* data, size_t size, std::string* why = nullptr);

// A single Cg -> GXP pre-compilation job exported by the PC host and compiled on Vita3K.
struct CgCompileJob {
    uint64_t key = 0;
    Stage stage = Stage::Vertex;
    std::string label;
    std::string source;
    std::vector<std::string> defines;
};

// Members share a compiler result, but each keeps its original key in the final pack.
struct LaunchGroup {
    std::vector<unsigned> jobs;
    std::vector<uint8_t> gxp;  // empty until restored or compiled
};
std::vector<LaunchGroup> group_launch_jobs(const std::vector<CgCompileJob>& jobs);
void restore_launch_groups(const std::vector<CgCompileJob>& jobs, std::vector<LaunchGroup>& groups,
                           const std::vector<uint8_t>& pack, const std::string& identity);

// Shared by the job exporter and GXM's optional sprite replay. Its key has no variant defines.
const CgCompileJob& sprite_grid_job();
const CgCompileJob& sprite_grid_base_job();
const CgCompileJob& sprite_alpha_job();

// Shared by the job exporter and GXM's Legacy Deferred / Shadow passes.
const CgCompileJob& legacy_prepass_vertex_job();
const CgCompileJob& legacy_prepass_fragment_job();
const CgCompileJob& legacy_prepass_copy_fragment_job();
const CgCompileJob& legacy_prepass_unshadowed_fragment_job();
const CgCompileJob& legacy_shadow_caster_vertex_job();
const CgCompileJob& legacy_shadow_depth_fragment_job();
const CgCompileJob& legacy_shadow_cutout_vertex_job();
const CgCompileJob& legacy_shadow_cutout_fragment_job();

// Binary job bundle (magic "RCGJ", version 1).
std::vector<uint8_t> encode_cg_jobs(const std::vector<CgCompileJob>& jobs);
bool decode_cg_jobs(const uint8_t* data, size_t size, std::vector<CgCompileJob>& out, std::string& why);

// Single-file pre-compiled GXP cache pack (magic "RGXP", version 1): stores many RGXC entries in
// one file (app0:shader-cache.bin) so Vita PFS startup and VPK installation avoid hundreds of
// individual file opens. Entries in the index are sorted by 64-bit cache key for binary search.
struct CachePackEntry {
    uint64_t key = 0;
    uint32_t offset = 0;
    uint32_t size = 0;
};
std::vector<uint8_t> encode_cache_pack(const std::vector<std::pair<uint64_t, std::vector<uint8_t>>>& entries);
// Validates the 12-byte RGXP header and returns the total header + index byte length (`12 + count * 16`),
// allowing callers to read only the index prefix of large shader packs before calling parse_cache_pack_index().
bool parse_cache_pack_header(const uint8_t* data, size_t size, uint64_t total_file_size, size_t& index_bytes_out,
                             std::string& why);
bool parse_cache_pack_index(const uint8_t* data, size_t size, size_t total_file_size,
                            std::vector<CachePackEntry>& out, std::string& why);
const CachePackEntry* find_in_cache_pack(const std::vector<CachePackEntry>& index, uint64_t key);

// A writable pack must cover this launch's jobs and pass the same checks as individual cache files.
bool valid_launch_pack(const std::vector<CgCompileJob>& jobs, const std::vector<uint8_t>& pack,
                       const std::string& identity, std::string& why);

}  // namespace radical::gfx::gxm
