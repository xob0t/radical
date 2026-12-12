// Texture packs: a game port's replacement for big source textures, served by the engine without
// changing the game's code (docs/texture-pack.md).
//
// A game port's build step cuts the frames a game draws out of its big source textures (atlases it
// decodes with ImageConversion.LoadImage) and packs them into small pages, then writes a manifest
// (render/texture_pack_manifest.h): each source by the SHA-256 and size of its encoded bytes, where
// each of its frames went, each page's file and SHA-256, and the shader passes the port declares
// may draw from pages. At run time:
//   - LoadImage on bytes that are one of the sources decodes nothing. The texture becomes the
//     source's stand-in: its size and metadata as LoadImage would set them, no pixels (adopt).
//   - A mesh draw whose main texture is a stand-in goes to the page holding the frame its UVs lie in,
//     with a copy of the mesh whose UVs are scaled into the page (map), drawn by the passes that bind
//     _MainTex; its other passes draw the mesh as it is. It does only when every pass that binds the
//     stand-in is declared to sample _MainTex at the mesh's uv0 and to use uv0 for nothing else
//     (kSamplesUV0, checked by the renderer against the programs' SHA-256, and on GXM against the Cg
//     programs' digests), the stand-in has no mips, and every texel the sampler's filter can reach
//     lies in the frame or the border the port copied around it. A frame is in its page at its place
//     in the source modulo the page's size, and the page is sampled with Repeat, so the page draw
//     reads the very texels, with the very weights, the source draw would: exact at any scale or
//     rotation, with point or bilinear filtering.
//   - A draw through a pass declared kZeroIndependent, at a value of the declared property that is 0
//     where the declaration says, draws without the stand-in's texels. Otherwise the stand-in decodes
//     its source, as the game would have (materialize). So does anything else that reaches a
//     stand-in's texels: another texture slot, GL, Blit, a pass the port didn't declare.
//   - Pages are read, checked against their SHA-256 (of the file: an LZ4 page is checked before it is
//     decoded, and must decode to exactly its size) and uploaded at their first draw, or read and
//     checked ahead on a worker thread when the manifest groups them (loading ahead, below), and evicted
//     least recently drawn first to stay within a budget of device bytes (the backend's own
//     allocation sizes), counting frees the GPU hasn't finished with. Pages a pending draw needs are
//     pinned, and pages the device's work in progress uses are kept until it ends, so a page has one
//     copy at a time. A page that is missing or damaged is never used: its draws fall back to the
//     source texture and the source mesh (materialize). A page the device or the CPU has no memory
//     for now isn't damaged: that draw is drawn from the source decoded for it alone (fallback), the
//     stand-in stays one, and the page is tried again from the next frame.
//   - Loading ahead (render/texture_pack_preload.h). The first draw from a page of a manifest group
//     queues the group's other pages for a worker thread, which reads each through the pack's folder,
//     checks its SHA-256 and prepares its texels. The draw that then needs one only makes the device
//     texture and copies them in; a page the worker is reading is waited for, and a queued one is
//     taken off the queue and read on the main thread, and one being read that budget pressure
//     cancelled is claimed back for that draw. The loader's buffers take at most
//     OpenOptions::preload_bytes of heap, counted until their upload is done, and a group queues only
//     pages that fit the budget's headroom (tried again in a later frame for the ones that didn't);
//     it takes no device memory, so the budget, eviction and fence rules are the ones above. Budget
//     pressure (a load that has to evict or wait, a reclaim, no memory) cancels the queue and drops
//     what was prepared. A newer group's pages are read first and may replace pages prepared for
//     older groups; pages no draw took within 3600 frames go too. No page is used before its
//     bytes match the manifest's SHA-256, on whichever thread read them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "gfx/device.h"
#include "render/texture_pack_manifest.h"

namespace radical {
class TextAsset;
}

namespace radical::render {
class Texture;
class Texture2D;
class Mesh;
}

namespace radical::render::texture_pack {

// No cap on the device bytes the pages hold. A budget of 0 is a cache of no capacity: a page is
// loaded for the draws that need it and goes as soon as nothing pending needs it.
constexpr size_t kNoBudget = SIZE_MAX;
constexpr size_t kDefaultPreloadBytes = size_t(32) << 20;
struct OpenOptions {
    // Pages only in the device's fast texture memory (gfx::TextureDesc::fast_memory_only; sceGxm:
    // CDRAM). A page that doesn't fit there isn't loaded: its draws use the one-frame fallback, unless
    // slow_memory_bytes lets it go to slower memory.
    bool pages_fast_memory_only = false;
    // With pages_fast_memory_only: a page that finds no fast memory, after everything that may go has gone, is made
    // in the device's slower memory (sceGxm: LPDDR) instead, while the pages there hold at most this many device bytes
    // (evicted ones count until the GPU is done with them). It stays there while it is drawn, as Unity's Vita player
    // keeps the pages that don't fit in video memory in main memory: it isn't tried in fast memory again at every
    // frame, and its draws don't decode its source. Pages there don't count against the budget, which is the fast
    // memory's; the least recently drawn of them makes room for another. 0: no page goes there.
    size_t slow_memory_bytes = 0;
    // Optional, with slow_memory_bytes: whether `bytes` more of slower memory may go to a page now (the host checks
    // what the CPU's heaps need). Null: always, within slow_memory_bytes.
    std::function<bool(size_t bytes)> slow_memory_allows;
    // If not empty, the SHA-256 (64 lower-case hex digits) the manifest's bytes must have: the pack
    // must be that version, or it isn't opened. A host that can't pin the folder (the Vita) is given
    // a folder that never changes, and this makes sure it is the one the port meant.
    std::string manifest_sha256;
    // Heap bytes the loader's buffers may take at once (texture_pack_preload.h): pages being read,
    // prepared, being uploaded and pooled, expanded texels included. 0: no loading ahead. Only a
    // manifest with page groups loads ahead.
    size_t preload_bytes = kDefaultPreloadBytes;
    // Optional writable directory for source-cache.bin (verified TextAsset -> source mappings, like shader-cache).
    std::string cache_dir;
};
// Opens a manifest; its containers are in the same folder, which stays open (pinned) until the pack
// closes (render/texture_pack_file.h, PackFolder). budget_bytes caps the device bytes the pages hold
// (kNoBudget: no cap; 0: none may stay). False, with the reason logged, if the manifest isn't usable.
// A pack already open is closed first. While it is open, the pack is gfx's reclaim handler
// (gfx::set_reclaim_handler): a texture or render target the device has no memory for evicts pages
// no pending draw needs, least recently drawn first, before it fails or goes to slower memory.
bool open(const std::string& manifest_path, size_t budget_bytes, const OpenOptions& options = {});
// Closes the pack: stand-ins become empty textures, pages and mesh copies go, and so does
// everything registered with on_close.
void close();
bool active();
// Monotonic counter bumped on open() and close(), so renderer caches invalidate across pack lifecycles.
uint64_t generation();
// Runs `f` when the pack closes (once): for resources made for this pack, such as a check's.
void on_close(std::function<void()> f);

// The declaration for a pair of programs (their SHA-256), or null if the port declared none.
const ManifestPass* declared_pass(const uint8_t vs_sha256[32], const uint8_t ps_sha256[32]);

// Where a source's encoded bytes can be read again (for materialize): sets data and size, using
// storage if it has to read them. Null: adopt looks for a persistent TextAsset holding the bytes.
using Reread = std::function<bool(std::vector<uint8_t>& storage, const uint8_t*& data, size_t& size)>;

// ImageConversion.LoadImage: true if `data` is one of the sources, after making `t` its stand-in.
// False (t untouched) for other bytes, and for a source with no way to read it again.
bool adopt(Texture2D* t, const uint8_t* data, size_t size, bool mark_non_readable, Reread reread = nullptr);
// Direct TextAsset adoption (Radical.TexturePack.LoadImage): identifies `text` without copying its bytes
// into managed memory, using source-cache.bin when verified on an earlier run or streaming its digest once.
bool adopt_text_asset(Texture2D* t, const TextAsset* text, bool mark_non_readable);
// TextAsset.bytes handed out a copy of `text`'s bytes at `data`: a hint for adopt, which then needn't
// look for the TextAsset by comparing every same-size one's bytes (render/texture_pack.cpp,
// find_text_asset). Called on the main thread. A hint's TextAsset is used only once its own bytes are
// known to be the source's (its size and XXH3-128); a wrong one (the array
// changed since, or collected and its memory reused) costs the full search.
void note_text_asset_bytes(const void* data, size_t size, const TextAsset* text);
// Tests: the TextAssets adopt and the fallback look among (in place of the assets loaded), and each one's
// reread (null: not persistent). A null `reread` goes back to the assets loaded.
void set_text_assets_for_tests(std::vector<const TextAsset*> loaded, std::function<Reread(const TextAsset*)> reread);
bool is_stand_in(const Texture* t);
// The stand-in's source decoded into it; from then on an ordinary texture.
void materialize(Texture2D* t);
void stand_in_gone(Texture2D* t);

// A mesh draw from a stand-in, moved to a page.
struct Mapping {
    std::shared_ptr<Mesh> mesh;  // the copy with page UVs; the draw holds it
    int page = -1;
    gfx::Sampler sampler;        // the page's: the stand-in's filter, Repeat
};
struct QuadMap {
    int page = -1;
    float ku = 1.0f, kv = 1.0f;
    gfx::Sampler sampler;
};
enum class MapResult {
    Mapped,
    NoFrame,      // the texels its UVs reach lie in no single frame and its border
    Unsupported,  // the sampler, the stand-in's mips or the mesh's data rule it out
};
// submesh < 0: every submesh.
MapResult map(Texture2D* stand_in, Mesh* mesh, int submesh, const gfx::Sampler& sampler, Mapping& out);
// Maps a single UV rect [u0, u1] x [v0, v1] of `stand_in` to its packed page and exact power-of-two
// torus UV scale (ku, kv), without creating a Mesh copy.
MapResult map_uv_rect(Texture2D* stand_in, double u0, double v0, double u1, double v1, const gfx::Sampler& sampler,
                      QuadMap& out);
const char* map_result_name(MapResult r);

// A page's device texture, loaded if needed and pinned until release(). Null if the page can't be
// used now, and `result` says why:
enum class Acquire {
    Ok,
    Unusable,  // missing, damaged, or bigger than the device can make: never used
    NoMemory,  // no device or CPU memory for it now (or no device): tried again from the next frame
};
gfx::Texture* acquire(int page, Acquire* result = nullptr);
void release(int page);
// For a draw whose page had no memory: the stand-in's source decoded into a device texture of its
// own, for this frame's draws only (freed at the next trim). The stand-in stays one. Null if that
// has no memory either: the draw then gets the shader's default texture, as an ordinary texture
// does whose device texture can't be made, and the next frame tries again.
gfx::Texture* fallback(Texture2D* stand_in);
// The end of a frame (the player calls it every frame): the fallbacks go, pages that had no memory
// may be tried again, and pages are evicted back within the budget where they can be, after the
// work in progress that kept them has ended.
void trim();

// A mesh going away: its copies go too (draws holding one keep it until they are done).
void forget_mesh(const Mesh* m);

// Counters the renderer reports into, for the stats lines.
enum class Outcome {
    Redirected,
    Independent,
    DecodedNoFrame,
    DecodedPass,
    DecodedUnsupported,
    DecodedPage,       // its page is unusable: the stand-in materialized
    FallbackNoMemory,  // its page had no memory: drawn from the fallback, the stand-in kept
    Count
};
void count(Outcome o, Texture2D* stand_in);

// The device bytes of the resident pages, in fast and in slower memory (OpenOptions::slow_memory_bytes).
size_t resident_bytes();
// The budget open() was given, in device bytes (kNoBudget: none).
size_t budget();
// The SHA-256 of the open manifest's bytes, in lower-case hex ("" when none is open).
const std::string& manifest_sha256();

// One frame's figures, for the per-frame record (player/stats.cpp, frames.tsv): counted since the
// last call, which the player makes once a frame, after trim(). Zeros when no pack is open.
struct FrameFigures {
    size_t resident = 0, in_flight = 0;  // device bytes at the frame's end
    uint32_t drawn = 0;                  // distinct pages drawn from
    uint32_t loads = 0, evictions = 0, waits = 0;
    double load_seconds = 0, wait_seconds = 0;  // loads (read, SHA-256, upload) and waits for the GPU
    uint32_t redirected = 0;   // draws that went to a page
    uint32_t from_source = 0;  // draws from a stand-in that didn't: decoded, or from a fallback
    // Loading ahead. loads = main_loads + preload_hits.
    uint32_t main_loads = 0;      // loads that read and checked the page on the main thread
    uint32_t preload_hits = 0;    // loads of pages the worker prepared (preload hits)
    uint32_t preload_waits = 0;   // of those, ones the main thread waited for while the worker read them
    double main_load_seconds = 0, preload_wait_seconds = 0;
    uint32_t preload_queued = 0;     // pages queued for the worker
    uint32_t preload_promoted = 0;   // queued pages moved up by a group the game named
    uint32_t hints = 0;              // groups the game's code named (preload_group calls)
    uint32_t preloaded = 0;          // pages the worker read and checked
    uint32_t preload_wasted = 0;     // prepared (or being prepared) and dropped undrawn
    uint32_t preload_cancelled = 0;  // queued and cancelled, or taken over by the main thread, before the worker read them
    double worker_seconds = 0;       // the worker's reading and checking, for the pages it finished in the frame
    // Read, hash and decode time on each thread. Open columns stay zero for the frame stats output.
    // The worker's time waiting at the gate is counted separately.
    double main_open_seconds = 0, main_read_seconds = 0, main_hash_seconds = 0, main_decode_seconds = 0;
    double worker_open_seconds = 0, worker_read_seconds = 0, worker_hash_seconds = 0, worker_decode_seconds = 0;
    double worker_gated_seconds = 0;
    size_t prepared_bytes = 0;       // the loader's heap bytes at the frame's end (prepared, being read or uploaded, pooled)
};
FrameFigures take_frame();

// How soon the game expects to draw a group it names (preload_group).
enum class PreloadPriority {
    kNow = 0,    // the scene it is cutting to now: read ahead of what is queued, as a draw's group is
    kLater = 1,  // a scene expected later: read behind every draw's group and every group named for now,
                 // and the first dropped when the loader's memory is short
};
// The game's code names a page group it expects to draw soon (a port's hook before a scene cut,
// docs/texture-pack.md, "Groups the game names"). Its pages that aren't resident, pending or
// unusable are queued for the loader thread in the group's order, as far as the budget's headroom
// goes (each page counted as a draw's group counts it) and as far as the lead goes: the loader's
// memory one trigger may take (OpenOptions::preload_bytes for now, half of it for later), its
// pending pages included. Pages already pending for an older trigger become this one's; a page pending
// for a group named for later that a name for now takes over is charged to the headroom then, as a new
// page is. Nothing is read or uploaded here, and nothing waits: the worker reads and checks them as
// it does a draw's group, within OpenOptions::preload_bytes, and the draws that come take them. A
// name no group has, a wrong guess or a late one costs nothing but the loader's memory and the
// card's time: what is drawn is decided by the draws alone, and budget pressure cancels the queue as
// before. Returns the pages queued (or moved up), 0 when nothing is read ahead (no groups, or
// preload_bytes 0), and -1 when no pack is open or it has no group of that name. Main thread only:
// it reads the budget and the GPU's fences, as the draws do. The game's code calls request_preload.
int preload_group(const std::string& name, PreloadPriority priority);
// The same, from any thread (the icall Radical.TexturePack.Preload): the name is looked up and the
// request kept, under a lock of its own, and the main thread applies it (preload_group) at its next
// draw from the pack or at the frame's end (trim), whichever comes first, in the order the requests
// came. A group already waiting is kept once, at the sooner priority. Returns 1 when the request is
// kept, 0 when nothing will be read ahead (loading ahead off, or 64 requests waiting already: dropped
// and counted), and -1 when no pack is open or it has no group of that name. Never waits for a read;
// the lock is held by the main thread only to copy the waiting requests out.
int request_preload(const std::string& name, PreloadPriority priority);
// The figures so far, for the probes.
struct Snapshot {
    size_t resident = 0, in_flight = 0, peak = 0, budget = 0;
    size_t worst_over = 0;  // the most resident + in flight ever was over the budget
    uint64_t loads = 0, evictions = 0, over_budget = 0, copies = 0, failed_allocations = 0;
    uint64_t fallbacks = 0, fallback_failures = 0;  // fallback textures made, and ones that had no memory
    uint64_t reclaims = 0, reclaim_evictions = 0;    // other allocations' calls, and the pages they evicted
    size_t reclaimed = 0;                            // and the device bytes that came back
    // Pages in slower memory (OpenOptions::slow_memory_bytes): their device bytes now (resident, and evicted ones the
    // GPU may still read), the most at once, loads there, evictions from there, and pages that found no room there.
    size_t slow_resident = 0, slow_in_flight = 0, slow_peak = 0;
    uint64_t slow_loads = 0, slow_evictions = 0, slow_refused = 0;
    int pinned = 0, bad = 0;
    uint64_t outcomes[int(Outcome::Count)] = {};
    // Loading ahead.
    uint64_t main_loads = 0, preload_hits = 0, preload_waits = 0, preload_skipped = 0, preload_pressure = 0;
    uint64_t preload_queued = 0, preloaded = 0, preload_failed = 0, preload_wasted = 0, preload_cancelled = 0;
    uint64_t group_retries = 0, preload_retried = 0;  // groups tried again for pages past the headroom, pages queued so
    // Groups the game's code named (preload_group): calls, ones for no group, the pages they queued (or moved up),
    // pages resident or pending already, pages past the budget's headroom; and queued pages moved up.
    uint64_t hints = 0, hints_unknown = 0, hint_queued = 0, hint_present = 0, hint_skipped = 0, preload_promoted = 0;
    uint64_t hint_past_lead = 0;  // pages past the loader's memory one trigger may take
    uint64_t hints_dropped = 0;   // requests dropped from a full request queue (request_preload)
    uint64_t preload_adopted = 0; // pages being read or prepared that a newer trigger took over
    uint64_t draw_promoted = 0;   // pages pending for a group named for later that a draw's group took over
    uint64_t preload_reclaimed = 0;  // pages cancelled while being read and claimed back by the draw that waited
    uint64_t pool_reuses = 0;        // the worker's reads into pooled buffers
    // The loader's heap bytes (texture_pack_preload.h): all its buffers, the ones being uploaded
    // (leased) and the pooled ones, now; and the most at once.
    size_t prepared_bytes = 0, prepared_peak = 0, preload_leased = 0, preload_pooled = 0;
    // The most the main thread's buffers for one page's read held (texels and compressed bytes).
    size_t main_buffers_peak = 0;
    // One budget for both threads' reads (texture_pack_preload.h): the most the loader's buffers and
    // a main-thread read held together; main reads that read-ahead gave way to, the prepared pages
    // dropped and the reads in progress waited for to make room for them; and pooled buffers given
    // back for a fresh one of a page's size.
    size_t buffers_peak = 0;
    uint64_t main_yields = 0, main_dropped = 0, main_drains = 0;
    // Time spent making texels (LZ4 decode, RGBA 4444 expansion), on the main thread and the worker.
    double main_decode_seconds = 0, worker_decode_seconds = 0;
    uint64_t worker_gated = 0, main_io = 0;
    uint64_t main_io_waited = 0;  // of the main reads, ones that waited for a call the worker had in flight
    // LoadImages of bytes of a source's size, hashed to see whether they are that source (adopt).
    uint64_t source_hashes = 0;
    // Their TextAssets: found by hint, by comparing bytes, hints whose TextAsset wasn't the source,
    // LoadImages whose source's TextAsset was known already; and rereads dropped for giving other bytes.
    uint64_t text_hints = 0, text_scans = 0, text_hints_wrong = 0, text_known = 0, reread_rejected = 0;
};
Snapshot snapshot();
// Whether pages are being read ahead (a manifest with groups, and preload_bytes > 0).
bool preloading();
// For the probes: waits until the worker has nothing queued or being read (at most `seconds`).
bool preload_settle(double seconds);
// For the probes: the worker sleeps this long before each read, so a probe can act while it reads.
void preload_test_delay_ms(int ms);
// For the probes: while paused, the worker starts no read.
void preload_test_pause(bool paused);
struct PageState {
    bool resident = false, bad = false;
    int pins = 0;
    uint32_t loads = 0;
    size_t device_bytes = 0;      // what the backend allocated for it (0 when not resident)
    bool slow = false;            // resident in slower memory (OpenOptions::slow_memory_bytes)
    const gfx::Texture* texture = nullptr;
};
PageState page_state(int page);
void log_window(int first, int last);
void log_run_end();

// For the draw check (texture_pack_check.cpp) and the stage tool.
const Manifest& manifest();
bool pages_rgba4444();

// The draw check (`radical --probe texture-pack`, and the Vita probe's step): every frame of every
// source (the first source_limit if > 0), drawn as quads from the source decoded as the game decodes
// it and from the stand-in (so from its page), in each variant, the two read back and compared.
// Frames bigger than the target are drawn in tiles. A source whose bytes the game's data doesn't
// hold gives a failed result, and so does a variant in which a draw didn't go to a page. With
// RGBA 4444 pages the source's texels are rounded the same way first.
struct CheckResult {
    int source = 0;
    std::string variant;
    int frames = 0, tiles = 0, draws = 0, redirected = 0;
    long long pixels_drawn = 0, pixels_differing = 0;
    int max_channel_difference = 0;
    bool failed = false;
    std::string why;  // when failed
};
// shader: the shader to draw with ("" for Hidden/BlitCopy); the manifest must declare its pass 0 as
// kSamplesUV0, or no draw goes to a page and every variant fails.
std::vector<CheckResult> check_draws(int source_limit, int target, const std::string& shader);

}  // namespace radical::render::texture_pack
