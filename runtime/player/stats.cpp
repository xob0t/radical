// Frame and memory statistics for the log; see stats.h.
#include "player/stats.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "audio/audio.h"
#include "core/frame_counts.h"
#include "core/kernel_objects.h"
#include "core/log.h"
#include "core/native_thread.h"
#include "core/object.h"
#include "core/platform.h"
#include "core/profile.h"
#include "physics2d/physics2d.h"
#include "gfx/device.h"
#include "gfx/gpu_cost.h"
#include "particles/particles.h"
#include "physics2d/physics2d.h"
#ifdef RADICAL_PHYSICS3D
#include "physics3d/world.h"
#endif
#include "player/director.h"
#include "player/first_use.h"
#include "player/player.h"
#include "player/frame_record.h"
#include "render/camera.h"
#include "render/geometry_pool.h"
#include "render/line.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_prewarm.h"
#include "render/sprite.h"
#include "serialize/bundle.h"
#include "render/texture_pack.h"
#include "render/texture_subst.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "serialize/asset_db.h"
#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/block_cache.h"
#include "serialize/pooled_fs.h"
#include "text/font.h"

namespace radical::player::stats {

namespace {

constexpr int kWindow = 300;     // frames per log line, as timing's
constexpr int kSkipFrames = 10;  // start-up frames left out of the whole-run figures

std::vector<float> g_window;  // work ms of the current window
std::vector<float> g_all;     // work ms of every frame after kSkipFrames
int g_window_first = -1;
int64_t g_last_gc_used = -1;
int g_slow_logged = 0;
int g_thread_lines = 0;
constexpr float kSlowMs = 50.0f;  // frames slower than this get their own line
constexpr int kSlowLines = 200;   // at most this many
// Frames slower than this also say which threads had the CPU (platform::thread_report; the PS Vita only), at most
// kThreadLines times: a stalled main thread is often one that a busy thread of higher priority keeps off its core.
constexpr float kThreadMs = 80.0f;
constexpr int kThreadLines = 60;
constexpr int kStartupFrames[] = {0, 100};  // frames whose end gets a "start-up" line

// The per-frame record (frames.tsv, player/frame_record.h): kColumns values a frame, then the host's.
const char* const kColumns[] = {"frame", "work_ms", "frame_ms", "excluded_ms", "trim_ms", "draw_mesh", "device_draws", "fixed_steps", "instantiated", "objects_loaded", "tp_resident_mib",
                                "tp_in_flight_mib", "tp_drawn", "tp_loads", "tp_evictions", "tp_waits", "tp_load_ms",
                                "tp_wait_ms", "tp_redirected", "tp_from_source", "tp_main_loads", "tp_preload_hits",
                                "tp_preload_waits", "tp_main_load_ms", "tp_preload_wait_ms", "tp_preload_queued",
                                "tp_preloaded", "tp_preload_wasted", "tp_preload_cancelled", "tp_worker_ms",
                                "tp_prepared_mib", "tp_main_read_ms", "tp_main_hash_ms", "tp_main_decode_ms",
                                "tp_worker_read_ms", "tp_worker_hash_ms", "tp_worker_decode_ms", "tp_main_open_ms",
                                "tp_worker_open_ms", "tp_worker_gated_ms", "tp_hints", "tp_preload_promoted", "au_plays", "au_clip_reads", "au_opens",
                                "au_main_ms", "au_start_ms", "au_read_ms", "au_open_ms", "au_file_ms",
                                "au_worker_reads", "au_worker_opens", "au_worker_ms", "au_starts", "au_start_delay_ms",
                                "au_waiting", "au_primes", "au_out_gaps", "au_out_gap_ms", "au_mix_max_ms",
                                "au_mix_ms", "host_ms"};
constexpr size_t kBaseColumns = sizeof kColumns / sizeof kColumns[0];
std::string g_frames_path;
bool g_frames_enabled = true;
std::vector<std::string> g_host_names;
std::function<void(std::vector<float>&)> g_host_values;
std::function<void(int)> g_host_frame_begin;
FrameRecord g_record;
bool g_record_tried = false;
std::vector<float> g_row;
double g_trim_seconds = 0;  // the last trim(), part of the frame's work
// Frames that loaded pages: their loads and load time, for the run's "texture-pack per frame" line.
std::vector<float> g_load_counts, g_load_ms;
size_t g_recorded_frames = 0;
double g_last_frame_end = -1;  // platform::now() at the previous frame_end (-1 before the first)

// Opt-in GPU timestamp record (RADICAL_GPU_PROFILE=1 -> gpu-profile.tsv beside frames.tsv).
std::FILE* g_gpu_file = nullptr;
bool g_gpu_file_tried = false;
std::string g_gpu_path;
std::vector<float> g_gpu_stages[int(gfx::Device::GpuStage::Count)];
uint64_t g_gpu_frames = 0;
uint64_t g_gpu_draws = 0, g_gpu_rt_switches = 0, g_gpu_state_changes = 0;
uint64_t g_gpu_tex_binds = 0, g_gpu_cb_uploads = 0, g_gpu_copies = 0;

// Per-frame draw figures of the current window.
struct DrawFrame {
    uint64_t draw_mesh, draw_mesh_now, device_draws, buffer_writes, buffer_write_bytes, batches, batched_draws;
};
std::vector<DrawFrame> g_draw_window;
DrawFrame g_draw_last{};

DrawFrame draw_totals() {
    const auto& r = render::render_counters();
    const auto& g = gfx::counters();
    return {r.draw_mesh, r.draw_mesh_now, g.draws, g.buffer_writes, g.buffer_write_bytes, r.batches, r.batched_draws};
}

double mib(double bytes) { return bytes / (1024.0 * 1024.0); }

// The q-quantile (0..1) of `v`, nearest rank; `v` is reordered.
float quantile(std::vector<float>& v, double q) {
    if (v.empty()) return 0;
    size_t k = size_t(q * double(v.size() - 1) + 0.5);
    std::nth_element(v.begin(), v.begin() + ptrdiff_t(k), v.end());
    return v[k];
}

void collect_gpu_timings(bool flush) {
    gfx::Device* dev = gfx::existing_device();
    if (!dev || !dev->gpu_profiling()) return;
    std::vector<gfx::Device::GpuFrameTiming> batch;
    dev->gpu_collect_timings(batch, flush);
    if (batch.empty()) return;
    if (!g_gpu_file_tried && !g_frames_path.empty()) {
        g_gpu_file_tried = true;
        const size_t slash = g_frames_path.find_last_of("/\\");
        g_gpu_path = (slash == std::string::npos ? std::string() : g_frames_path.substr(0, slash + 1)) + "gpu-profile.tsv";
        g_gpu_file = std::fopen(g_gpu_path.c_str(), "wb");
        if (g_gpu_file) {
            if (dev->gpu_timings_are_cpu_submit()) {
                std::fputs("frame\tcpu_submit_frame_ms\tcpu_scene_draw_ms\tcpu_post_process_ms\tcpu_hdr_copy_ms\t"
                           "cpu_ui_canvas_ms\tcpu_final_resolve_ms\tdraws\trt_switches\tstate_changes\ttexture_binds\t"
                           "cb_uploads\tcopies\n",
                           g_gpu_file);
            } else {
                std::fputs("frame\tgpu_frame_ms\tscene_draw_ms\tpost_process_ms\thdr_copy_ms\tui_canvas_ms\t"
                           "final_resolve_ms\tdraws\trt_switches\tstate_changes\ttexture_binds\tcb_uploads\tcopies\n",
                           g_gpu_file);
            }
        } else {
            RWARN("gpu-profile", "couldn't open %s", g_gpu_path.c_str());
        }
    }
    using S = gfx::Device::GpuStage;
    for (const auto& t : batch) {
        if (g_gpu_file) {
            std::fprintf(g_gpu_file, "%d\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%u\t%u\t%u\t%u\t%u\t%u\n",
                         t.frame, t.stage_ms[int(S::Frame)], t.stage_ms[int(S::SceneDraw)],
                         t.stage_ms[int(S::PostProcess)], t.stage_ms[int(S::HdrCopy)],
                         t.stage_ms[int(S::UiCanvas)], t.stage_ms[int(S::FinalResolve)],
                         t.draws, t.rt_switches, t.state_changes, t.texture_binds, t.cb_uploads, t.copies);
        }
        if (t.frame >= kSkipFrames) {
            for (int s = 0; s < int(S::Count); s++) g_gpu_stages[s].push_back(t.stage_ms[s]);
            g_gpu_frames++;
            g_gpu_draws += t.draws;
            g_gpu_rt_switches += t.rt_switches;
            g_gpu_state_changes += t.state_changes;
            g_gpu_tex_binds += t.texture_binds;
            g_gpu_cb_uploads += t.cb_uploads;
            g_gpu_copies += t.copies;
        }
    }
}

void finish_gpu_profile() {
    collect_gpu_timings(true);
    gfx::Device* dev = gfx::existing_device();
    const bool cpu_submit = dev && dev->gpu_timings_are_cpu_submit();
    if (g_gpu_file) {
        std::fclose(g_gpu_file);
        g_gpu_file = nullptr;
        RLOG("gpu-profile", "per-frame %s timings: %s",
             cpu_submit ? "CPU-submit (submitting thread, not GPU time)" : "GPU", g_gpu_path.c_str());
    }
    if (g_gpu_frames == 0) return;
    using S = gfx::Device::GpuStage;
    auto p50 = [](int s) {
        std::vector<float> v = g_gpu_stages[s];
        return quantile(v, 0.5);
    };
    auto p99 = [](int s) {
        std::vector<float> v = g_gpu_stages[s];
        return quantile(v, 0.99);
    };
    const uint64_t skipped = dev ? dev->gpu_ring_skipped() : 0;
    const double inv = 1.0 / double(g_gpu_frames);
    RLOG("gpu-profile",
         "run (frames %d on, %llu frames, %llu skipped ring full): %s p50 %.3f p99 %.3f ms "
         "(scene %.3f, postfx %.3f, hdr_copy %.3f, ui %.3f, resolve %.3f ms p50%s); "
         "per frame avg: draws %.1f, rt_switches %.1f, state_changes %.1f, tex_binds %.1f, cb_uploads %.1f, copies %.1f",
         kSkipFrames, (unsigned long long)g_gpu_frames, (unsigned long long)skipped,
         cpu_submit ? "cpu_submit_frame" : "gpu_frame", p50(int(S::Frame)),
         p99(int(S::Frame)), p50(int(S::SceneDraw)), p50(int(S::PostProcess)), p50(int(S::HdrCopy)),
         p50(int(S::UiCanvas)), p50(int(S::FinalResolve)),
         cpu_submit ? "; CPU submit time, not GPU time" : "",
         double(g_gpu_draws) * inv, double(g_gpu_rt_switches) * inv, double(g_gpu_state_changes) * inv,
         double(g_gpu_tex_binds) * inv, double(g_gpu_cb_uploads) * inv, double(g_gpu_copies) * inv);
}

size_t texture_device_bytes(const gfx::Texture* t) {
    if (!t) return 0;
    size_t total = 0;
    int w = t->desc.width, h = t->desc.height;
    for (int m = 0; m < std::max(1, t->desc.mips); m++) {
        total += gfx::image_size(t->desc.format, std::max(1, w), std::max(1, h));
        w >>= 1;
        h >>= 1;
    }
    return total;
}

void add_property_sheet_bytes(const render::PropertySheet& ps, HeapBytes& h) {
    h.add(ps.all().capacity() * sizeof(std::pair<int32_t, render::PropValue>));
    for (const auto& kv : ps.all()) h.add(kv.second.heap_bytes());
}

void add_renderer_base_bytes(const render::Renderer* r, HeapBytes& h) { r->add_renderer_memory(h); }

void add_curve_bytes(const particles::Curve& c, HeapBytes& h) {
    h.add(c.keys.capacity() * sizeof(NativeKeyframe));
    h.add(c.segs.capacity() * sizeof(particles::Curve::Seg));
}

void add_minmax_curve_bytes(const particles::MinMaxCurve& c, HeapBytes& h) {
    if (!c.curves) return;
    const auto& cv = *c.curves.raw();
    h.add(sizeof(particles::MinMaxCurve::Curves));
    add_curve_bytes(cv.max_curve, h);
    if (cv.min_curve) {
        h.add(sizeof(particles::Curve));
        add_curve_bytes(*cv.min_curve.raw(), h);
    }
}

void add_minmax_gradient_bytes(const particles::MinMaxGradient& g, HeapBytes& h) {
    if (!g.gradients) return;
    h.add(sizeof(particles::MinMaxGradient::Gradients));
    if (g.gradients.raw()->min_gradient) h.add(sizeof(particles::Gradient));
}

void add_particle_config_bytes(const particles::SystemConfig& c, HeapBytes& h) {
    h.add(sizeof(particles::SystemConfig));
    add_minmax_curve_bytes(c.main.start_delay, h);
    add_minmax_curve_bytes(c.main.start_lifetime, h);
    add_minmax_curve_bytes(c.main.start_speed, h);
    add_minmax_curve_bytes(c.main.start_size, h);
    add_minmax_curve_bytes(c.main.start_size_y, h);
    add_minmax_curve_bytes(c.main.start_size_z, h);
    add_minmax_curve_bytes(c.main.start_rotation_x, h);
    add_minmax_curve_bytes(c.main.start_rotation_y, h);
    add_minmax_curve_bytes(c.main.start_rotation, h);
    add_minmax_curve_bytes(c.main.gravity_modifier, h);
    add_minmax_gradient_bytes(c.main.start_color, h);
    add_minmax_curve_bytes(c.emission.rate_over_time, h);
    add_minmax_curve_bytes(c.emission.rate_over_distance, h);
    h.add(c.emission.bursts.capacity() * sizeof(particles::Burst));
    for (const auto& b : c.emission.bursts) add_minmax_curve_bytes(b.count, h);
    add_minmax_curve_bytes(c.shape.radius.speed, h);
    add_minmax_curve_bytes(c.shape.arc.speed, h);
    if (const auto* v = c.velocity.raw()) {
        h.add(sizeof(particles::VelocityModule));
        add_minmax_curve_bytes(v->x, h);
        add_minmax_curve_bytes(v->y, h);
        add_minmax_curve_bytes(v->z, h);
        add_minmax_curve_bytes(v->orbital_x, h);
        add_minmax_curve_bytes(v->orbital_y, h);
        add_minmax_curve_bytes(v->orbital_z, h);
        add_minmax_curve_bytes(v->offset_x, h);
        add_minmax_curve_bytes(v->offset_y, h);
        add_minmax_curve_bytes(v->offset_z, h);
        add_minmax_curve_bytes(v->radial, h);
        add_minmax_curve_bytes(v->speed_modifier, h);
    }
    if (const auto* l = c.limit_velocity.raw()) {
        h.add(sizeof(particles::LimitVelocityModule));
        add_minmax_curve_bytes(l->x, h);
        add_minmax_curve_bytes(l->y, h);
        add_minmax_curve_bytes(l->z, h);
        add_minmax_curve_bytes(l->magnitude, h);
        add_minmax_curve_bytes(l->drag, h);
    }
    if (const auto* f = c.force.raw()) {
        h.add(sizeof(particles::ForceModule));
        add_minmax_curve_bytes(f->x, h);
        add_minmax_curve_bytes(f->y, h);
        add_minmax_curve_bytes(f->z, h);
    }
    if (const auto* iv = c.inherit_velocity.raw()) {
        h.add(sizeof(particles::InheritVelocityModule));
        add_minmax_curve_bytes(iv->curve, h);
    }
    if (const auto* cm = c.color.raw()) {
        h.add(sizeof(particles::ColorModule));
        add_minmax_gradient_bytes(cm->gradient, h);
    }
    if (const auto* cm = c.color_by_speed.raw()) {
        h.add(sizeof(particles::ColorBySpeedModule));
        add_minmax_gradient_bytes(cm->gradient, h);
    }
    if (const auto* s = c.size.raw()) {
        h.add(sizeof(particles::SizeModule));
        add_minmax_curve_bytes(s->x, h);
        add_minmax_curve_bytes(s->y, h);
        add_minmax_curve_bytes(s->z, h);
    }
    if (const auto* s = c.size_by_speed.raw()) {
        h.add(sizeof(particles::SizeBySpeedModule));
        add_minmax_curve_bytes(s->x, h);
        add_minmax_curve_bytes(s->y, h);
        add_minmax_curve_bytes(s->z, h);
    }
    if (const auto* r = c.rotation.raw()) {
        h.add(sizeof(particles::RotationModule));
        add_minmax_curve_bytes(r->x, h);
        add_minmax_curve_bytes(r->y, h);
        add_minmax_curve_bytes(r->z, h);
    }
    if (const auto* r = c.rotation_by_speed.raw()) {
        h.add(sizeof(particles::RotationBySpeedModule));
        add_minmax_curve_bytes(r->x, h);
        add_minmax_curve_bytes(r->y, h);
        add_minmax_curve_bytes(r->z, h);
    }
    if (const auto* n = c.noise.raw()) {
        h.add(sizeof(particles::NoiseModule));
        add_minmax_curve_bytes(n->strength, h);
        add_minmax_curve_bytes(n->strength_y, h);
        add_minmax_curve_bytes(n->strength_z, h);
        add_minmax_curve_bytes(n->scroll_speed, h);
        add_minmax_curve_bytes(n->position_amount, h);
        add_minmax_curve_bytes(n->rotation_amount, h);
        add_minmax_curve_bytes(n->size_amount, h);
    }
    if (const auto* ts = c.texture_sheet.raw()) {
        h.add(sizeof(particles::TextureSheetModule));
        add_minmax_curve_bytes(ts->frame_over_time, h);
        add_minmax_curve_bytes(ts->start_frame, h);
        h.add(ts->sprite_ids.capacity() * sizeof(int32_t));
        h.add(ts->cache_ids.capacity() * sizeof(int32_t));
        h.add(ts->cache_frames.capacity() * sizeof(particles::ResolvedSpriteFrame));
    }
    if (const auto* sub = c.sub_emitters.raw()) {
        h.add(sizeof(particles::SubEmittersModule));
        h.add(sub->emitters.capacity() * sizeof(particles::SubEmitter));
    }
    if (const auto* col = c.collision.raw()) {
        h.add(sizeof(particles::CollisionModule));
        add_minmax_curve_bytes(col->dampen, h);
        add_minmax_curve_bytes(col->bounce, h);
        add_minmax_curve_bytes(col->lifetime_loss, h);
        h.add(col->plane_ids.capacity() * sizeof(int32_t));
    }
    if (const auto* trig = c.trigger.raw()) {
        h.add(sizeof(particles::TriggerModule));
        h.add(trig->collider_ids.capacity() * sizeof(int32_t));
    }
}

HeapBytes object_native_bytes(const Object* o, std::unordered_set<const void*>& seen_shared,
                              anim::MemoryStats& anim_mem, render::ShaderMemoryStats& shader_mem) {
    HeapBytes h;
    if (const void* np = o->name.pool_key(); np && seen_shared.insert(np).second) h.add(o->name.heap_bytes());
    switch (o->class_id) {
        case ClassID::GameObject: {
            const auto* go = static_cast<const GameObject*>(o);
            h.add(sizeof(GameObject));
            h.add(go->components.capacity() * sizeof(Component*));
            break;
        }
        case ClassID::Transform: {
            const auto* t = static_cast<const Transform*>(o);
            h.add(sizeof(Transform));
            h.add(t->children.capacity() * sizeof(Transform*));
            break;
        }
        case ClassID::RectTransform: {
            const auto* t = static_cast<const RectTransform*>(o);
            h.add(sizeof(RectTransform));
            h.add(t->children.capacity() * sizeof(Transform*));
            break;
        }
        case ClassID::MonoBehaviour:
            h.add(sizeof(MonoBehaviour));
            break;
        case ClassID::MonoScript: {
            const auto* ms = static_cast<const MonoScript*>(o);
            h.add(sizeof(MonoScript));
            h.add(string_heap_bytes(ms->class_name));
            h.add(string_heap_bytes(ms->name_space));
            h.add(string_heap_bytes(ms->assembly_name));
            break;
        }
        case ClassID::Camera:
            h.add(sizeof(Camera));
            break;
        case ClassID::Animator: {
            const auto* a = static_cast<const Animator*>(o);
            h.add(sizeof(Animator));
            anim::add_animator_memory(a, seen_shared, h, &anim_mem);
            break;
        }
        case ClassID::PlayableDirector: {
            const auto* pd = static_cast<const PlayableDirector*>(o);
            h.add(sizeof(PlayableDirector));
            h.add(pd->scene_bindings.capacity() * sizeof(PlayableDirector::SceneBinding));
            h.add(pd->exposed_references.capacity() * sizeof(PlayableDirector::ExposedReference));
            h.add(pd->activation_tracks.capacity() * sizeof(PlayableDirector::ActivationTrackState));
            for (const auto& at : pd->activation_tracks)
                h.add(at.clips.capacity() * sizeof(PlayableDirector::ActivationTrackState::Clip));
            h.add(pd->animation_tracks.capacity() * sizeof(PlayableDirector::AnimationTrackState));
            for (const auto& at : pd->animation_tracks) {
                h.add(at.layers.capacity() * sizeof(std::vector<PlayableDirector::AnimationClipState>));
                for (const auto& l : at.layers) h.add(l.capacity() * sizeof(PlayableDirector::AnimationClipState));
            }
            h.add(pd->audio_tracks.capacity() * sizeof(PlayableDirector::AudioTrackState));
            for (const auto& at : pd->audio_tracks)
                h.add(at.clips.capacity() * sizeof(PlayableDirector::AudioClipState));
            break;
        }
        case ClassID::AnimationClip: {
            const auto* clip = static_cast<const AnimationClip*>(o);
            h.add(sizeof(AnimationClip));
            if (clip->data && seen_shared.insert(clip->data.get()).second) {
                const anim::ClipData& d = *clip->data;
                h.add(sizeof(anim::ClipData));
                h.add(d.seg_begin.capacity() * sizeof(uint32_t));
                h.add(d.segs.capacity() * sizeof(anim::Segment));
                h.add(d.dense.capacity() * sizeof(float));
                h.add(d.constants.capacity() * sizeof(float));
                h.add(d.constant_eulers.capacity() * sizeof(anim::ClipData::ConstantEuler));
                h.add(d.euler_index.capacity() * sizeof(uint32_t));
                h.add(d.bindings.capacity() * sizeof(anim::Binding));
                h.add(d.events.capacity() * sizeof(anim::Event));
                for (const auto& e : d.events) {
                    h.add(string_heap_bytes(e.function));
                    h.add(string_heap_bytes(e.string_param));
                }
                h.add(d.pptrs.capacity() * sizeof(anim::ClipData::PPtrRef));
                h.add(d.pptr_ids.capacity() * sizeof(int32_t));
                h.add(d.pptr_resolved.capacity() * sizeof(uint8_t));
            }
            break;
        }
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController: {
            const auto* ctrl = static_cast<const RuntimeAnimatorController*>(o);
            h.add(sizeof(RuntimeAnimatorController));
            h.add(ctrl->clips.capacity() * sizeof(AnimationClip*));
            h.add(ctrl->overrides.capacity() * sizeof(std::pair<AnimationClip*, AnimationClip*>));
            if (ctrl->data && seen_shared.insert(ctrl->data.get()).second) {
                const anim::ControllerData& d = *ctrl->data;
                h.add(sizeof(anim::ControllerData));
                h.add(d.layers.capacity() * sizeof(anim::Layer));
                h.add(d.state_machines.capacity() * sizeof(anim::StateMachine));
                for (const auto& sm : d.state_machines) {
                    h.add(sm.states.capacity() * sizeof(anim::State));
                    for (const auto& st : sm.states) {
                        h.add(st.blend_tree_index.capacity() * sizeof(int32_t));
                        h.add(st.blend_trees.capacity() * sizeof(anim::BlendTree));
                        h.add(st.transitions.capacity() * sizeof(anim::Transition));
                    }
                    h.add(sm.any_state.capacity() * sizeof(anim::Transition));
                }
                h.add(d.parameters.capacity() * sizeof(anim::Parameter));
                h.add(d.names.bucket_count() * sizeof(void*));
                for (const auto& kv : d.names) {
                    h.add(sizeof(void*) + sizeof(std::pair<const uint32_t, std::string>));
                    h.add(string_heap_bytes(kv.second));
                }
            }
            anim::add_controller_plan_memory(ctrl, seen_shared, h, &anim_mem);
            break;
        }
        case ClassID::TextAsset: {
            const auto* t = static_cast<const TextAsset*>(o);
            h.add(sizeof(TextAsset));
            h.add(string_heap_bytes(t->bytes));
            break;
        }
        case ClassID::Font:
            h.add(static_cast<const text::Font*>(o)->native_bytes());
            break;
        case ClassID::AudioClip: {
            const auto* c = static_cast<const AudioClip*>(o);
            h.add(sizeof(AudioClip));
            h.add(string_heap_bytes(c->resource.path));
            break;
        }
        case ClassID::AudioSource:
            h.add(sizeof(audio::AudioSourceComponent));
            break;
        case ClassID::Texture2D: {
            const auto* t = static_cast<const render::Texture2D*>(o);
            h.add(sizeof(render::Texture2D));
            h.add(t->pixels.capacity());
            break;
        }
        case ClassID::RenderTexture:
            h.add(sizeof(render::RenderTexture));
            break;
        case ClassID::Mesh:
            return static_cast<const render::Mesh*>(o)->native_bytes();
        case ClassID::Material: {
            const auto* m = static_cast<const render::Material*>(o);
            h.add(sizeof(render::Material));
            if (m->pass_cache_) {
                HeapBytes mch;
                render::add_material_pass_cache_memory(m, seen_shared, mch);
                h.add(mch);
                shader_mem.material_caches.add(mch);
                ++shader_mem.material_cache_count;
            }
            add_property_sheet_bytes(m->props, h);
            h.add(m->keywords.capacity() * sizeof(std::string));
            for (const auto& k : m->keywords) h.add(string_heap_bytes(k));
            break;
        }
        case ClassID::Shader: {
            const auto* sh = static_cast<const render::Shader*>(o);
            h.add(sizeof(render::Shader));
            if (sh->data) {
                HeapBytes sdh;
                render::add_shader_data_memory(sh->data.get(), seen_shared, sdh);
                if (sdh.cost > 0) {
                    h.add(sdh);
                    shader_mem.shader_data.add(sdh);
                    ++shader_mem.shader_data_count;
                }
            }
            break;
        }
        case ClassID::Sprite: {
            const auto* s = static_cast<const render::Sprite*>(o);
            h.add(sizeof(render::Sprite));
            h.add(s->secondary_textures.capacity() * sizeof(render::Sprite::SecondaryTexture));
            for (const auto& st : s->secondary_textures) h.add(string_heap_bytes(st.name));
            h.add(s->positions.capacity() * sizeof(Vector3));
            h.add(s->uvs.capacity() * sizeof(Vector2));
            h.add(s->indices.capacity() * sizeof(uint16_t));
            break;
        }
        case ClassID::SpriteRenderer: {
            const auto* r = static_cast<const render::SpriteRenderer*>(o);
            h.add(sizeof(render::SpriteRenderer));
            add_renderer_base_bytes(r, h);
            break;
        }
        case ClassID::MeshRenderer: {
            const auto* r = static_cast<const render::MeshRenderer*>(o);
            h.add(sizeof(render::MeshRenderer));
            add_renderer_base_bytes(r, h);
            break;
        }
        case ClassID::SkinnedMeshRenderer: {
            const auto* r = static_cast<const render::SkinnedMeshRenderer*>(o);
            h.add(sizeof(render::SkinnedMeshRenderer));
            h.add(r->bone_ids.capacity() * sizeof(int32_t));
            add_renderer_base_bytes(r, h);
            break;
        }
        case ClassID::MeshFilter:
            h.add(sizeof(render::MeshFilter));
            break;
        case ClassID::SpriteMask: {
            const auto* r = static_cast<const render::SpriteMask*>(o);
            h.add(sizeof(render::SpriteMask));
            add_renderer_base_bytes(r, h);
            break;
        }
        case ClassID::SpriteShapeRenderer: {
            const auto* r = static_cast<const render::SpriteShapeRenderer*>(o);
            h.add(sizeof(render::SpriteShapeRenderer));
            add_renderer_base_bytes(r, h);
            h.add(r->indices.capacity() * sizeof(uint16_t));
            h.add(r->positions.capacity() * sizeof(Vector3));
            h.add(r->uv0.capacity() * sizeof(Vector2));
            h.add(r->normals.capacity() * sizeof(Vector3));
            h.add(r->tangents.capacity() * sizeof(Vector4));
            h.add(r->colors.capacity() * sizeof(render::SpriteShapeRenderer::Rgba8));
            h.add(r->segments.capacity() * sizeof(render::SpriteShapeRenderer::Segment));
            h.add(r->sprites.capacity() * sizeof(render::Sprite*));
            break;
        }
        case ClassID::LineRenderer: {
            const auto* r = static_cast<const render::LineRenderer*>(o);
            h.add(sizeof(render::LineRenderer));
            add_renderer_base_bytes(r, h);
            h.add(r->positions.capacity() * sizeof(Vector3));
            add_curve_bytes(r->width_curve, h);
            break;
        }
        case ClassID::TrailRenderer: {
            const auto* r = static_cast<const render::TrailRenderer*>(o);
            h.add(sizeof(render::TrailRenderer));
            add_renderer_base_bytes(r, h);
            add_curve_bytes(r->width_curve, h);
            break;
        }
        case ClassID::CanvasRenderer: {
            const auto* r = static_cast<const render::CanvasRenderer*>(o);
            h.add(sizeof(render::CanvasRenderer));
            if (const auto* d = r->data()) {
                h.add(sizeof(render::CanvasRenderer::Data));
                if (d->gpu_cache) h.add(sizeof(render::CanvasRenderer::Data::GpuCache));
                h.add(d->materials.capacity() * sizeof(render::Material*));
                h.add(d->pop_materials.capacity() * sizeof(render::Material*));
                h.add(d->secondary_textures.capacity() * sizeof(render::CanvasRenderer::SecondaryTexture));
                h.add(d->mesh_data.channels.capacity() * sizeof(render::CanvasMesh::Channel));
                for (const auto& c : d->mesh_data.channels) h.add(c.data.capacity());
                h.add(d->mesh_data.submeshes.capacity() * sizeof(render::CanvasMesh::SubMesh));
                for (const auto& s : d->mesh_data.submeshes) h.add(s.data.capacity());
            }
            break;
        }
        case ClassID::Canvas:
            h.add(sizeof(render::Canvas));
            break;
        case ClassID::CanvasGroup:
            h.add(sizeof(render::CanvasGroup));
            break;
        case ClassID::SortingGroup:
            h.add(sizeof(render::SortingGroup));
            break;
        case ClassID::ParticleSystem: {
            const auto* ps = static_cast<const particles::ParticleSystem*>(o);
            h.add(sizeof(particles::ParticleSystem));
            h.add(ps->particles.capacity() * sizeof(particles::Particle));
            h.add(ps->burst_cycles_done.capacity() * sizeof(int32_t));
            h.add(ps->sub_instances.capacity() * sizeof(particles::SubInstance));
            if (ps->physics_state) {
                const auto& st = *ps->physics_state;
                h.add(sizeof(particles::ParticlePhysicsState));
                h.add(st.collision_events.capacity() * sizeof(particles::ParticleCollisionEvent));
                h.add(st.collision_notify_gos.capacity() * sizeof(int32_t));
                for (const auto& tv : st.trigger_events) h.add(tv.capacity() * sizeof(particles::TriggerParticleEntry));
            }
            if (ps->config && seen_shared.insert(ps->config.get()).second)
                add_particle_config_bytes(*ps->config, h);
            break;
        }
        case ClassID::ParticleSystemRenderer: {
            const auto* r = static_cast<const particles::ParticleSystemRenderer*>(o);
            h.add(sizeof(particles::ParticleSystemRenderer));
            add_renderer_base_bytes(r, h);
            break;
        }
        case ClassID::Rigidbody2D:
            h.add(sizeof(physics2d::Rigidbody2D));
            break;
        case ClassID::CircleCollider2D:
        case ClassID::PolygonCollider2D:
        case ClassID::BoxCollider2D:
        case ClassID::CompositeCollider2D:
        case ClassID::EdgeCollider2D:
        case ClassID::CapsuleCollider2D: {
            const auto* c = static_cast<const physics2d::Collider2D*>(o);
            h.add(sizeof(physics2d::Collider2D));
            h.add(c->paths.capacity() * sizeof(std::vector<Vector2>));
            for (const auto& p : c->paths) h.add(p.capacity() * sizeof(Vector2));
            h.add(c->points.capacity() * sizeof(Vector2));
            h.add(c->fixtures.capacity() * sizeof(b2Fixture*));
            break;
        }
        case ClassID::PhysicsMaterial2D:
            h.add(sizeof(physics2d::PhysicsMaterial2D));
            break;
        case ClassID::PlatformEffector2D:
            h.add(sizeof(physics2d::PlatformEffector2D));
            break;
        case ClassID::SpringJoint2D:
        case ClassID::HingeJoint2D:
        case ClassID::RelativeJoint2D:
        case ClassID::TargetJoint2D:
            h.add(sizeof(physics2d::Joint2D));
            break;
#ifdef RADICAL_PHYSICS3D
        case ClassID::PhysicsMaterial:
            h.add(sizeof(physics3d::PhysicsMaterial));
            break;
#endif
        case ClassID::Grid:
            h.add(sizeof(render::Grid));
            break;
        case ClassID::Tilemap:
            h.add(sizeof(render::Tilemap));
            break;
        case ClassID::TilemapRenderer: {
            const auto* r = static_cast<const render::TilemapRenderer*>(o);
            h.add(sizeof(render::TilemapRenderer));
            add_renderer_base_bytes(r, h);
            break;
        }
        case ClassID::Placeholder:
            h.add(sizeof(Placeholder));
            break;
        default:
            h.add(sizeof(Object));
            break;
    }
    return h;
}

bool periodic_full_memory_log() {
    static const bool on = [] {
        const char* v = std::getenv("RADICAL_MEM_LOG");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}

void log_kernel_objects(const char* when) {
    const std::string k = platform::kernel_object_summary();
    if (!k.empty()) RLOG("mem", "%s: %s", when, k.c_str());
}

void log_memory(const char* when) {
    log_kernel_objects(when);
    // A figure that can't be read is logged as "unavailable", never as 0 MiB.
    auto figure = [](bool ok, double bytes) {
        if (!ok) return std::string("unavailable");
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.1f MiB", mib(bytes));
        return std::string(buf);
    };
    const platform::ProcessMemory pm = platform::process_memory();
    if (pm.private_bytes < 0 || pm.working_set < 0) {
        RWARN_ONCE("mem", "%s: process figures unavailable", platform::process_memory_error().c_str());
    }
    int64_t gc_heap = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : -1;
    int64_t gc_used = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : -1;

    std::map<ClassID, int> count;
    std::map<ClassID, HeapBytes> class_bytes;
    HeapBytes objects_total;
    std::unordered_set<const void*> seen_shared;
    anim::MemoryStats anim_mem;
    render::ShaderMemoryStats shader_mem;
    size_t tex_cpu = 0, tex_dev = 0, rt_dev = 0, mesh_cpu = 0, mesh_dev = 0;
    HeapBytes mesh_native;
    const ObjectSnapshot live_objs = all_objects();
    for (Object* o : live_objs) {
        count[o->class_id]++;
        HeapBytes ob = object_native_bytes(o, seen_shared, anim_mem, shader_mem);
        class_bytes[o->class_id].add(ob);
        objects_total.add(ob);
        switch (o->class_id) {
            case ClassID::Texture2D: {
                auto* t = static_cast<render::Texture2D*>(o);
                tex_cpu += t->pixels.capacity();
                tex_dev += texture_device_bytes(t->tex.get());
                break;
            }
            case ClassID::RenderTexture: {
                auto* t = static_cast<render::RenderTexture*>(o);
                rt_dev += texture_device_bytes(t->color.get()) + texture_device_bytes(t->depth.get());
                break;
            }
            case ClassID::Mesh: {
                mesh_native.add(static_cast<render::Mesh*>(o)->native_bytes());
                break;
            }
            default:
                break;
        }
    }
    // Mesh data: the shared blobs (each counted once) and the geometry pool's device memory.
    render::MeshBlobStats blobs = render::mesh_blob_stats();
    mesh_cpu = blobs.data_bytes;
    render::geometry::Stats gv = render::geometry::stats(gfx::BufferKind::Vertex),
                            gi = render::geometry::stats(gfx::BufferKind::Index);
    mesh_dev = gv.used + gi.used;
    const ObjectTableMemory otm = object_table_memory();
    const HeapBytes ot_total = otm.total();
    RLOG("mem",
         "%s: private %s, working set %s, GC heap %s (used %s); objects %zu: "
         "GameObject %d, MonoBehaviour %d, Mesh %d, Texture2D %d, RenderTexture %d, Material %d, Shader %d, "
         "AudioSource %d, AudioClip %d, Font %d; Texture2D %.1f MiB CPU + %.1f MiB device, texture pack pages %.1f MiB device, "
         "RenderTexture %.1f MiB device, "
         "Mesh %.2f MiB CPU + %.2f MiB device; Mesh objects %.2f MiB native (%zu heap blocks, %.2f MiB with heap "
         "overhead), mesh blobs %zu (%zu uploaded), %.2f MiB with heap overhead; geometry pool %zu + %zu buffers, %.2f "
         "MiB; object tables %.2f MiB with heap overhead; device buffers %lld vertex + %lld index, %.2f MiB",
         when, figure(pm.private_bytes >= 0, double(pm.private_bytes)).c_str(), figure(pm.working_set >= 0, double(pm.working_set)).c_str(),
         figure(gc_heap >= 0, double(gc_heap)).c_str(), figure(gc_used >= 0, double(gc_used)).c_str(),
         live_objs.size(), count[ClassID::GameObject],
         count[ClassID::MonoBehaviour], count[ClassID::Mesh], count[ClassID::Texture2D], count[ClassID::RenderTexture],
         count[ClassID::Material], count[ClassID::Shader], count[ClassID::AudioSource], count[ClassID::AudioClip],
         count[ClassID::Font],
         mib(double(tex_cpu)), mib(double(tex_dev)), mib(double(render::texture_pack::resident_bytes())), mib(double(rt_dev)), mib(double(mesh_cpu)), mib(double(mesh_dev)),
         mib(double(mesh_native.requested)), mesh_native.blocks, mib(double(mesh_native.cost)), blobs.blobs,
         blobs.uploaded, mib(double(blobs.heap.cost)), gv.pages, gi.pages, mib(double(gv.capacity + gi.capacity)),
         mib(double(ot_total.cost)), (long long)gfx::counters().buffers_live[0],
         (long long)gfx::counters().buffers_live[1],
         mib(double(gfx::counters().buffer_bytes_live[0] + gfx::counters().buffer_bytes_live[1])));

    // Detailed subsystem breakdown (asset index, cached serialized structs/blobs, schemas, object tables, per-class).
    serialize::AssetDatabase::MemoryStats dbm;
    if (assets::is_open()) dbm = assets::db().memory_stats();
    const assets::TableMemoryStats atm = assets::table_memory_stats();
    const audio::MemoryStats aum = audio::memory_stats();
    const managed::WrapperCounts wc = managed::wrapper_counts();
    const double wrapper_bytes = double(wc.slots) * sizeof(void*) + double(wc.handles) * sizeof(void*);
    const double audio_bytes =
        double(aum.in_memory_bytes + aum.read_ahead_bytes + aum.fsb5_bank_bytes + aum.reverb_bytes);
    // Tables the engine keeps for the run, beside the objects (each a few hundred KiB at most on a big scene).
    const player::TableMemory ptm = player::table_memory();
    const HeapBytes first_use_list = first_use::list_memory();
    const HeapBytes physics_steps = physics2d::step_cache_memory();
    const physics2d::WorldMemoryStats p2d_world = physics2d::world_memory_stats();
    const HeapBytes particle_plays = particles::identity_plays_memory();
    const HeapBytes particle_mesh_shapes = particles::mesh_shape_cache_memory();
    const HeapBytes particle_cfg_cache = particles::system_config_cache_memory();
    const particles::SystemConfigCacheStats particle_cfg_stats = particles::system_config_cache_stats();
    RadicalDn2CppBridgeMemoryStats dn2cpp_bridge{};
    if (il2cpp::radical_dn2cpp_bridge_memory_stats) il2cpp::radical_dn2cpp_bridge_memory_stats(&dn2cpp_bridge);
    anim_mem.pools = anim::pool_memory_bytes();
    shader_mem.frame_cache = render::frame_shader_cache_memory();
    const size_t tables_cost = ptm.find_index.cost + ptm.script_lists.cost + first_use_list.cost + physics_steps.cost +
                               p2d_world.heap.cost + particle_plays.cost + particle_mesh_shapes.cost +
                               particle_cfg_cache.cost + anim_mem.pools.cost + shader_mem.frame_cache.cost +
                               static_cast<size_t>(dn2cpp_bridge.total_bytes);
    const double db_cache_structs_mib = mib(double(dbm.cached_structs.cost));
    const double db_cache_raw_mib = mib(double(dbm.cached_raw_blobs.cost));
    const double asset_tables_mib = mib(double(atm.cache.cost + atm.origin.cost + atm.loaded.cost + atm.exec_order.cost));
    const double field_res_mib = mib(double(atm.field_results.cost));
    const double objs_mib = mib(double(objects_total.cost));
    const double objs_req_mib = mib(double(objects_total.requested));
    // On Vita, private_bytes is C heap only (mallinfo().arena) while Boehm GC lives in separate kernel
    // memory blocks; only include gc_heap in accounted_mib on platforms where private_bytes includes it.
    const double accounted_gc_mib =
#ifdef __vita__
        0.0;
#else
        (gc_heap > 0 ? mib(double(gc_heap)) : 0.0);
#endif
    const double accounted_mib =
        mib(double(dbm.file_index.cost + dbm.file_types.cost + dbm.file_read_caches.cost + dbm.data_bundle.cost +
                   dbm.schemas.cost +
                   dbm.programs.cost + dbm.cached_structs.cost + dbm.cached_raw_blobs.cost + dbm.resource_index.cost +
                   dbm.scratch.cost + atm.cache.cost + atm.origin.cost + atm.loaded.cost + atm.field_results.cost +
                   atm.exec_order.cost + ot_total.cost + objects_total.cost + blobs.heap.cost + tables_cost)) +
        mib(audio_bytes + wrapper_bytes) + accounted_gc_mib;
    const double private_mib = pm.private_bytes >= 0 ? mib(double(pm.private_bytes)) : -1.0;
    const double avg_obj = live_objs.empty() ? 0.0 : double(objects_total.cost) / double(live_objs.size());
    RLOG("mem",
         "%s breakdown: asset_index %.2f MiB (%zu objs in %zu files), asset_types %.2f MiB, read_caches %.2f MiB (%zu files), "
         "bundle %.2f MiB, "
         "schemas %.2f MiB, programs %.2f MiB, resource_idx %.2f MiB, db_scratch %.2f MiB, db_cache_structs %.2f MiB (%zu entries), "
         "db_cache_raw %.2f MiB (%zu blobs), assets_tables %.2f MiB (cache %.2f + origin %.2f + loaded %.2f + exec %.2f), "
         "field_results %.2f MiB (%zu), object_tables %.2f MiB (slots %.2f + live %.2f + classes %.2f + moved %.2f/%zu), "
         "objects %.2f MiB (req %.2f, %zu blks, %.0f B/obj), mesh_blobs %.2f MiB, audio %.2f MiB (%zu clips, %.2f in-mem + %.2f ahead), "
         "wrappers %.2f MiB (%u/%u slots, %u handles), GC %.2f MiB (used %.2f); accounted %.1f MiB vs private %.1f MiB (delta %.1f MiB)",
         when, mib(double(dbm.file_index.cost)), dbm.total_indexed_objects, dbm.total_files,
         mib(double(dbm.file_types.cost)), mib(double(dbm.file_read_caches.cost)), dbm.read_cache_files,
         mib(double(dbm.data_bundle.cost)),
         mib(double(dbm.schemas.cost)), mib(double(dbm.programs.cost)), mib(double(dbm.resource_index.cost)),
         mib(double(dbm.scratch.cost)), db_cache_structs_mib, dbm.cached_objects, db_cache_raw_mib, dbm.cached_raw_count,
         asset_tables_mib, mib(double(atm.cache.cost)), mib(double(atm.origin.cost)), mib(double(atm.loaded.cost)),
         mib(double(atm.exec_order.cost)), field_res_mib, atm.field_result_count, mib(double(ot_total.cost)),
         mib(double(otm.slots.cost)), mib(double(otm.live.cost)), mib(double(otm.classes.cost)),
         mib(double(otm.moved.cost)), otm.moved_count, objs_mib, objs_req_mib, objects_total.blocks, avg_obj,
         mib(double(blobs.heap.cost)), mib(audio_bytes), aum.clips_ready, mib(double(aum.in_memory_bytes)),
         mib(double(aum.read_ahead_bytes)), mib(wrapper_bytes), wc.kept, wc.slots, wc.handles,
         gc_heap > 0 ? mib(double(gc_heap)) : 0.0, gc_used > 0 ? mib(double(gc_used)) : 0.0, accounted_mib,
         private_mib, private_mib >= 0 ? private_mib - accounted_mib : 0.0);

    RLOG("mem",
         "%s tables: first_use_list %.2f MiB, find_index %.2f MiB, script_lists %.2f MiB, physics_step_caches %.2f MiB, "
         "physics2d_world %.2f MiB (%d bodies, %d fixtures, %d joints, %d contacts, %d proxies), "
         "particle_seed_plays %.2f MiB, particle_cfg_cache %.2f MiB (%zu live, %llu hits/%llu misses), "
         "anim_subsystems %.2f MiB (runtimes %.2f/%zu, bind_caches %.2f/%zu, timelines %.2f/%zu, ctrl_plans %.2f/%zu, pools %.2f), "
         "shader_subsystems %.2f MiB (shader_data %.2f/%zu, mat_pass_caches %.2f/%zu, frame_cache %.2f), "
         "dn2cpp_bridge %.2f MiB (classes %.2f/%u+%u, tables %.2f, members %.2f/%u+%u, dyn %.2f, icalls %.2f, %llu blks), "
         "audio bank headers %.2f MiB (%zu banks), reverb delays %.2f MiB",
         when, mib(double(first_use_list.cost)), mib(double(ptm.find_index.cost)), mib(double(ptm.script_lists.cost)),
         mib(double(physics_steps.cost)), mib(double(p2d_world.heap.cost)), p2d_world.bodies, p2d_world.fixtures,
         p2d_world.joints, p2d_world.contacts, p2d_world.proxies, mib(double(particle_plays.cost)),
         mib(double(particle_cfg_cache.cost)), particle_cfg_stats.live_entries,
         (unsigned long long)particle_cfg_stats.hits, (unsigned long long)particle_cfg_stats.misses,
         mib(double(anim_mem.runtimes.cost + anim_mem.bind_caches.cost + anim_mem.timelines.cost +
                    anim_mem.controller_plans.cost + anim_mem.pools.cost)),
         mib(double(anim_mem.runtimes.cost)), anim_mem.runtime_count, mib(double(anim_mem.bind_caches.cost)),
         anim_mem.bind_cache_count, mib(double(anim_mem.timelines.cost)), anim_mem.timeline_count,
         mib(double(anim_mem.controller_plans.cost)), anim_mem.controller_plan_count, mib(double(anim_mem.pools.cost)),
         mib(double(shader_mem.shader_data.cost + shader_mem.material_caches.cost + shader_mem.frame_cache.cost)),
         mib(double(shader_mem.shader_data.cost)), shader_mem.shader_data_count,
         mib(double(shader_mem.material_caches.cost)), shader_mem.material_cache_count,
         mib(double(shader_mem.frame_cache.cost)), mib(double(dn2cpp_bridge.total_bytes)),
         mib(double(dn2cpp_bridge.static_classes_bytes)), dn2cpp_bridge.static_class_count,
         dn2cpp_bridge.dynamic_class_count, mib(double(dn2cpp_bridge.static_tables_bytes)),
         mib(double(dn2cpp_bridge.lazy_members_bytes)), dn2cpp_bridge.loaded_field_classes,
         dn2cpp_bridge.loaded_method_classes, mib(double(dn2cpp_bridge.dynamic_meta_bytes)),
         mib(double(dn2cpp_bridge.icalls_bytes)), (unsigned long long)dn2cpp_bridge.total_blocks,
         mib(double(aum.fsb5_bank_bytes)), aum.fsb5_banks,
         mib(double(aum.reverb_bytes)));

    std::vector<std::pair<ClassID, HeapBytes>> ranked(class_bytes.begin(), class_bytes.end());
    std::sort(ranked.begin(), ranked.end(),
              [](const auto& a, const auto& b) { return a.second.cost > b.second.cost; });
    std::string cls_line;
    const size_t limit = std::min<size_t>(12, ranked.size());
    for (size_t i = 0; i < limit; i++) {
        const ClassID cid = ranked[i].first;
        const HeapBytes& hb = ranked[i].second;
        const int n = count[cid];
        char entry[128];
        // Avoid C99 %zu in direct std::snprintf: vitasdk newlib printf prints literal "zu"
        // (RLOG rewrites %zu through portable_format(), direct std::snprintf does not).
        std::snprintf(entry, sizeof entry, "%s%s %d (%.2f MiB, %.0f B/obj, %llu blks)", i ? ", " : "",
                      class_id_name(cid), n, mib(double(hb.cost)), n > 0 ? double(hb.cost) / double(n) : 0.0,
                      static_cast<unsigned long long>(hb.blocks));
        cls_line += entry;
    }
    RLOG("mem", "%s classes: %s", when, cls_line.c_str());

    // GPU memory attribution (CDRAM vs LPDDR, prewarmed drawn vs never-drawn, RTs, tilemap chunks).
    if (gfx::Device* dev = gfx::existing_device()) {
        struct TexBucket {
            size_t count = 0;
            size_t fast_bytes = 0;
            size_t slow_bytes = 0;
        };
        TexBucket prewarm_drawn, prewarm_unused, prewarm_unused_inactive;
        TexBucket tilemap_drawn, tilemap_unused;
        TexBucket game_drawn, game_unused;
        struct TexRow {
            const render::Texture2D* t = nullptr;
            size_t bytes = 0;
            bool fast = true;
            bool used = false;
        };
        std::vector<TexRow> unused_prewarm_rows, drawn_prewarm_rows, game_rows;
        size_t temp_rt_cnt = 0, temp_rt_idle_cnt = 0, temp_rt_fast = 0, temp_rt_slow = 0, temp_rt_depth = 0;
        size_t scene_rt_cnt = 0, scene_rt_fast = 0, scene_rt_slow = 0, scene_rt_depth = 0;
        std::vector<const render::RenderTexture*> live_rts;

        for (Object* o : live_objs) {
            if (o->class_id == ClassID::Texture2D) {
                auto* t = static_cast<render::Texture2D*>(o);
                if (!t->tex) continue;
                const size_t b = dev->texture_memory(t->tex.get());
                const bool fast = dev->texture_in_fast_memory(t->tex.get());
                const bool used = dev->texture_ever_used(t->tex.get());
                auto add = [&](TexBucket& bk) {
                    bk.count++;
                    if (fast) bk.fast_bytes += b;
                    else bk.slow_bytes += b;
                };
                if (t->upload_origin == render::Texture2D::UploadOrigin::ScenePrewarm) {
                    if (used) {
                        add(prewarm_drawn);
                        drawn_prewarm_rows.push_back({t, b, fast, used});
                    } else {
                        add(prewarm_unused);
                        if (t->prewarm_from_inactive) add(prewarm_unused_inactive);
                        unused_prewarm_rows.push_back({t, b, fast, used});
                    }
                } else if (t->upload_origin == render::Texture2D::UploadOrigin::TilemapPrewarm) {
                    add(used ? tilemap_drawn : tilemap_unused);
                } else {
                    add(used ? game_drawn : game_unused);
                    game_rows.push_back({t, b, fast, used});
                }
            } else if (o->class_id == ClassID::RenderTexture) {
                auto* rt = static_cast<render::RenderTexture*>(o);
                if (!rt->created()) continue;
                live_rts.push_back(rt);
                const size_t cb = rt->color ? dev->texture_memory(rt->color.get()) : 0;
                const bool cfast = !rt->color || dev->texture_in_fast_memory(rt->color.get());
                const size_t db = rt->depth ? dev->texture_memory(rt->depth.get()) : 0;
                if (rt->temporary) {
                    temp_rt_cnt++;
                    if (!rt->temporary_in_use) temp_rt_idle_cnt++;
                    if (cfast) temp_rt_fast += cb;
                    else temp_rt_slow += cb;
                    temp_rt_depth += db;
                } else {
                    scene_rt_cnt++;
                    if (cfast) scene_rt_fast += cb;
                    else scene_rt_slow += cb;
                    scene_rt_depth += db;
                }
            }
        }
        const render::TilemapMemoryStats tms = render::tilemap_memory_stats();
        RLOG("mem",
             "%s gpu-attr: prewarm_drawn %zu (%.2f fast + %.2f slow MiB), "
             "prewarm_NEVER_drawn %zu (%.2f fast + %.2f slow MiB; inactive-only %zu = %.2f+%.2f MiB), "
             "tilemap_tex drawn %zu (%.2f+%.2f) / unused %zu (%.2f+%.2f MiB), "
             "game_tex drawn %zu (%.2f+%.2f) / unused %zu (%.2f+%.2f MiB); "
             "temp_RT %zu (%zu idle, color %.2f+%.2f, depth %.2f MiB), "
             "scene_RT %zu (color %.2f+%.2f, depth %.2f MiB); "
             "tilemap_chunks %zu/%zu gpu (%zu/%zu prewarmed rnd, static %.2f + anim %.2f MiB gpu, %.2f MiB cpu)",
             when, prewarm_drawn.count, mib(double(prewarm_drawn.fast_bytes)), mib(double(prewarm_drawn.slow_bytes)),
             prewarm_unused.count, mib(double(prewarm_unused.fast_bytes)), mib(double(prewarm_unused.slow_bytes)),
             prewarm_unused_inactive.count, mib(double(prewarm_unused_inactive.fast_bytes)),
             mib(double(prewarm_unused_inactive.slow_bytes)), tilemap_drawn.count,
             mib(double(tilemap_drawn.fast_bytes)), mib(double(tilemap_drawn.slow_bytes)), tilemap_unused.count,
             mib(double(tilemap_unused.fast_bytes)), mib(double(tilemap_unused.slow_bytes)), game_drawn.count,
             mib(double(game_drawn.fast_bytes)), mib(double(game_drawn.slow_bytes)), game_unused.count,
             mib(double(game_unused.fast_bytes)), mib(double(game_unused.slow_bytes)), temp_rt_cnt, temp_rt_idle_cnt,
             mib(double(temp_rt_fast)), mib(double(temp_rt_slow)), mib(double(temp_rt_depth)), scene_rt_cnt,
             mib(double(scene_rt_fast)), mib(double(scene_rt_slow)), mib(double(scene_rt_depth)), tms.gpu_chunks,
             tms.built_chunks, tms.prewarmed_renderers, tms.renderers, mib(double(tms.static_gpu_bytes)),
             mib(double(tms.anim_gpu_bytes)), mib(double(tms.cpu_staging_bytes)));

        const render::ColdTextureReclaimStats cold = render::cold_texture_reclaim_stats();
        if (cold.evictions > 0 || cold.reuploads > 0) {
            RLOG("mem", "%s cold-lru-evict: evicted %llu (%.2f MiB), re-uploaded %llu (%.2f MiB)", when,
                 (unsigned long long)cold.evictions, mib(double(cold.bytes_reclaimed)),
                 (unsigned long long)cold.reuploads, mib(double(cold.bytes_reuploaded)));
        }
        auto dump_top = [&](const char* label, std::vector<TexRow>& rows, size_t max_n) {
            if (rows.empty()) return;
            std::sort(rows.begin(), rows.end(), [](const TexRow& a, const TexRow& b) { return a.bytes > b.bytes; });
            std::string s;
            const size_t n = std::min(max_n, rows.size());
            for (size_t i = 0; i < n; i++) {
                const auto& r = rows[i];
                char buf[160];
                std::snprintf(buf, sizeof buf, "%s%s(%dx%d f%d %.0fK %s h%d%s)", i ? ", " : "",
                              r.t->name.c_str(), r.t->tex->desc.width, r.t->tex->desc.height, int(r.t->tex->desc.format),
                              double(r.bytes) / 1024.0, r.fast ? "CD" : "LP", r.t->prewarm_scene_handle,
                              r.t->prewarm_from_inactive ? " inact" : "");
                s += buf;
            }
            RLOG("mem", "%s %s (top %zu/%zu): %s", when, label, n, rows.size(), s.c_str());
        };
        if (periodic_full_memory_log()) {
            dump_top("prewarm-NEVER-drawn", unused_prewarm_rows, 25);
            dump_top("prewarm-drawn", drawn_prewarm_rows, 15);
            dump_top("game-loaded-tex", game_rows, 15);
            if (!live_rts.empty()) {
                std::string rts;
                for (size_t i = 0; i < live_rts.size(); i++) {
                    const auto* rt = live_rts[i];
                    const size_t cb = rt->color ? dev->texture_memory(rt->color.get()) : 0;
                    const size_t db = rt->depth ? dev->texture_memory(rt->depth.get()) : 0;
                    const bool cfast = !rt->color || dev->texture_in_fast_memory(rt->color.get());
                    char buf[160];
                    std::snprintf(buf, sizeof buf, "%s%s(%dx%d %s%s c=%.0fK/%s d=%.0fK)", i ? ", " : "",
                                  rt->name.c_str(), rt->width, rt->height, rt->temporary ? "tmp" : "scn",
                                  rt->temporary ? (rt->temporary_in_use ? ":use" : ":idle") : "",
                                  double(cb) / 1024.0, cfast ? "CD" : "LP", double(db) / 1024.0);
                    rts += buf;
                }
                RLOG("mem", "%s live-RTs (%zu): %s", when, live_rts.size(), rts.c_str());
            }
#ifdef __vita__
            gfx::gxm::log_heap_layout(when);
#endif
        }
    }
}

// O(1) periodic memory line during gameplay: avoids walking 150k+ live Objects, Mesh::native_bytes(),
// BlobTable slots, or mallinfo() on the game thread every 300 frames (which stalled Vita by ~300-350 ms).
// The full walk still runs at end of run, or every 300 frames when RADICAL_MEM_LOG=1 is set.
void log_memory_light(const char* when) {
    auto figure = [](bool ok, double bytes) {
        if (!ok) return std::string("unavailable");
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.1f MiB", mib(bytes));
        return std::string(buf);
    };
    int64_t gc_heap = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : -1;
    int64_t gc_used = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : -1;
    render::geometry::Stats gv = render::geometry::stats(gfx::BufferKind::Vertex),
                            gi = render::geometry::stats(gfx::BufferKind::Index);
    RLOG("mem",
         "%s: GC heap %s (used %s); objects %zu; texture pack pages %.1f MiB device; geometry pool %zu + %zu buffers, "
         "%.2f MiB; device buffers %lld vertex + %lld index, %.2f MiB",
         when, figure(gc_heap >= 0, double(gc_heap)).c_str(), figure(gc_used >= 0, double(gc_used)).c_str(),
         live_object_count(), mib(double(render::texture_pack::resident_bytes())), gv.pages, gi.pages,
         mib(double(gv.capacity + gi.capacity)), (long long)gfx::counters().buffers_live[0],
         (long long)gfx::counters().buffers_live[1],
         mib(double(gfx::counters().buffer_bytes_live[0] + gfx::counters().buffer_bytes_live[1])));
    log_kernel_objects(when);
}

void log_draws(int first, int last) {
    if (g_draw_window.empty()) return;
    double n = double(g_draw_window.size());
    double dm = 0, now = 0, dev = 0, writes = 0, bytes = 0, batches = 0, batched = 0;
    uint64_t dm_max = 0, dev_max = 0;
    for (const DrawFrame& f : g_draw_window) {
        dm += double(f.draw_mesh);
        now += double(f.draw_mesh_now);
        dev += double(f.device_draws);
        writes += double(f.buffer_writes);
        bytes += double(f.buffer_write_bytes);
        batches += double(f.batches);
        batched += double(f.batched_draws);
        dm_max = std::max(dm_max, f.draw_mesh);
        dev_max = std::max(dev_max, f.device_draws);
    }
    RLOG("stats",
         "frames %d-%d: per frame DrawMesh %.1f (max %llu), DrawMeshNow %.1f, device draws %.1f (max %llu), "
         "batches %.1f of %.1f draws, buffer writes %.1f (%.1f KiB)",
         first, last, dm / n, (unsigned long long)dm_max, now / n, dev / n, (unsigned long long)dev_max, batches / n,
         batched / n, writes / n, bytes / n / 1024.0);
    g_draw_window.clear();
}

// The record's end, and the texture pack's per-frame summary line.
void end_record() {
    serialize::log_descriptor_stats("end of run");
    if (render::texture_pack::active()) {
        if (g_load_counts.empty()) {
            RLOG("stats", "texture-pack per frame: no frame loaded a page");
        } else {
            const size_t n = g_load_counts.size();
            std::vector<float> loads = g_load_counts, loaded_ms = g_load_ms;
            float l50 = quantile(loads, 0.5), l99 = quantile(loads, 0.99), lmax = *std::max_element(loads.begin(), loads.end());
            float t50 = quantile(loaded_ms, 0.5), t99 = quantile(loaded_ms, 0.99);
            float tmax = *std::max_element(loaded_ms.begin(), loaded_ms.end());
            RLOG("stats", "texture-pack per frame: %zu of %zu frames loaded pages; among them loads p50 %.0f p99 %.0f max %.0f, "
                 "load time p50 %.2f p99 %.2f max %.2f ms", n, g_recorded_frames, l50, l99, lmax, t50, t99, tmax);
        }
    }
    physics2d::log_event_hash_summary();
    if (profile::enabled() && !g_frames_path.empty()) {
        profile::log("end of run");
        std::string path = g_frames_path;
        const size_t slash = path.find_last_of("/\\");
        path = (slash == std::string::npos ? std::string() : path.substr(0, slash + 1)) + "profile.tsv";
        if (profile::write_tsv(path.c_str())) RLOG("profile", "every counter: %s", path.c_str());
        else RWARN("profile", "couldn't write %s", path.c_str());
    }
    finish_gpu_profile();
    if (gfx::gpu_cost::enabled()) {
        if (gfx::Device* dev = gfx::existing_device()) dev->gpu_cost_flush();
        gfx::gpu_cost::finish();
    }
    if (!g_record.is_open() && !g_record.failed()) return;
    const bool ok = g_record.close();
    if (!ok) {
        RERROR("stats", "per-frame record %s: %s; it holds %zu frames, %zu more were not recorded", g_frames_path.c_str(),
               g_record.error().c_str(), g_record.rows_written(), g_record.rows_dropped());
    } else if (g_record.truncated()) {
        RWARN("stats", "per-frame record %s: %zu frames, then truncated at its limit: %zu more were not recorded",
              g_frames_path.c_str(), g_record.rows_written(), g_record.rows_dropped());
    } else {
        RLOG("stats", "per-frame record: %s (%zu frames)", g_frames_path.c_str(), g_record.rows_written());
    }
}

// The record is opened at the first frame's end, when the host's columns are known.
void record(const float* base, size_t n) {
    if (g_frames_path.empty() || !g_frames_enabled) return;
    if (!g_record_tried) {
        g_record_tried = true;
        std::vector<std::string> cols(std::begin(kColumns), std::end(kColumns));
        cols.insert(cols.end(), g_host_names.begin(), g_host_names.end());
        FrameRecord::Options opts;
        opts.async = true;
#ifdef __vita__
        // On PS Vita, flushing frames.tsv to ux0: every 2 s triggers periodic 0.65-2.0 s SD write stalls
        // that block audio and texture-pack reads. Batch 600 rows (~20 s at 30 fps / 10 s at 60 fps)
        // on the async writer thread and flush explicitly on Vita power/app suspend.
        opts.chunk_rows = 600;
#endif
        if (!g_record.open(g_frames_path, cols, opts))
            RERROR("stats", "per-frame record %s: %s; no frames are recorded", g_frames_path.c_str(), g_record.error().c_str());
    }
    if (!g_record.recording()) {
        g_record.add(nullptr, 0);  // counted as dropped while the file is open (past its limit, or after a failure)
        return;
    }
    g_row.assign(base, base + n);
    const double t0 = platform::now();
    const size_t at = g_row.size();
    if (g_host_values) g_host_values(g_row);
    g_row.resize(at + g_host_names.size(), 0.0f);
    g_row[kBaseColumns - 1] = float((platform::now() - t0) * 1000);  // host_ms: the host's columns, not in work_ms
    switch (g_record.add(g_row.data(), g_row.size())) {
        case FrameRecord::Add::Truncated:
            RWARN("stats", "per-frame record %s: its limit of %zu frames is reached; later frames are not recorded",
                  g_frames_path.c_str(), g_record.rows_written());
            break;
        case FrameRecord::Add::Failed:
            RERROR("stats", "per-frame record %s: %s; later frames are not recorded (%zu are in the file)",
                   g_frames_path.c_str(), g_record.error().c_str(), g_record.rows_written());
            break;
        default:
            break;
    }
}

}  // namespace

void trim() {
    // Pages the frame's scenes kept past the budget go once the device can let them (texture_pack.h). It may wait for
    // the GPU, so the player calls it before it takes the frame's work time.
    const double t0 = platform::now();
    render::texture_pack::trim();
    g_trim_seconds = platform::now() - t0;
}

namespace {

// RADICAL_PROFILE_WINDOW=<first>-<last> (with RADICAL_PROFILE=1): profile-window.tsv beside frames.tsv holds the
// counters' calls and times over those frames alone, so a steady stretch (a fight, past its loads) can be read without
// start-up or the slow-frame breakdowns' bias toward slow frames. Frames over RADICAL_PROFILE_WINDOW_MAX_MS (default
// 100) are left out as load stalls.
struct ProfileWindow {
    int first = -1, last = -1;
    bool begun = false, written = false;
    int frames = 0, excluded = 0;
    double work_ms = 0, max_ms = 100;
};
ProfileWindow& profile_window() {
    static ProfileWindow w = [] {
        ProfileWindow r;
        const char* v = std::getenv("RADICAL_PROFILE_WINDOW");
        int a = -1, b = -1;
        if (v && std::sscanf(v, "%d-%d", &a, &b) == 2 && a > 0 && b >= a) {
            r.first = a;
            r.last = b;
            if (const char* m = std::getenv("RADICAL_PROFILE_WINDOW_MAX_MS"); m && std::atof(m) > 0) r.max_ms = std::atof(m);
        } else if (v && *v) {
            RWARN("profile", "RADICAL_PROFILE_WINDOW=%s isn't <first>-<last> (frames, first > 0): no window profile", v);
        }
        return r;
    }();
    return w;
}

void profile_window_frame(int frame, float ms) {
    if (!profile::enabled() || g_frames_path.empty()) return;
    ProfileWindow& w = profile_window();
    if (w.first < 0 || w.written) return;
    if (!w.begun) {
        // The window opens at the end of the frame before it (or at the first frame after it, if that one is late).
        if (frame < w.first - 1) return;
        profile::window_begin();
        w.begun = true;
        if (frame == w.first - 1) return;
    }
    if (ms > w.max_ms) {
        profile::window_exclude_frame();
        w.excluded++;
    } else {
        w.frames++;
        w.work_ms += ms;
    }
    if (frame < w.last) return;
    w.written = true;
    std::string path = g_frames_path;
    const size_t slash = path.find_last_of("/\\");
    path = (slash == std::string::npos ? std::string() : path.substr(0, slash + 1)) + "profile-window.tsv";
    if (profile::write_window_tsv(path.c_str(), w.first, frame, w.frames, w.work_ms, w.excluded))
        RLOG("profile", "frames %d-%d: %s", w.first, frame, path.c_str());
    else
        RWARN("profile", "couldn't write %s", path.c_str());
}

}  // namespace

void frame_end(int frame, double work_seconds) {
    // Less test tooling (profile::Excluded: the screenshots), as every per-frame figure is.
    float ms = float(std::max(0.0, work_seconds - profile::frame_excluded_seconds()) * 1000.0);
    // frame_ms: the wall time since the previous frame ended, that frame's pacing wait and then this frame's work; the
    // frame interval as the game loop runs it. Test tooling's time (the screenshots) is left out, as from work_ms.
    const double end = platform::now();
    const float frame_ms = g_last_frame_end >= 0
                               ? float(std::max(0.0, end - g_last_frame_end - profile::frame_excluded_seconds()) * 1000.0)
                               : ms;
    g_last_frame_end = end;
    // A slow frame with the GC's used bytes before and after: a drop means a collection ran.
    int64_t gc_used = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : -1;
    if (ms >= kSlowMs && frame > 0 && g_slow_logged < kSlowLines) {
        g_slow_logged++;
        if (gc_used >= 0 && g_last_gc_used >= 0)
            RLOG("stats", "slow frame %d: %.1f ms; GC used %.1f to %.1f MiB%s", frame, ms, mib(double(g_last_gc_used)),
                 mib(double(gc_used)), gc_used < g_last_gc_used ? " (a collection ran)" : "");
        else
            RLOG("stats", "slow frame %d: %.1f ms; GC used unavailable", frame, ms);
    }
    if (ms >= kThreadMs && frame > 0 && g_thread_lines < kThreadLines) {
        const std::string threads = platform::thread_report();
        if (!threads.empty()) {
            g_thread_lines++;
            RLOG("stats", "slow frame %d: %s", frame, threads.c_str());
        }
    }
    // RADICAL_THREAD_CPU_EVERY=<n>: every n frames, which threads had the CPU since the last report (the slow frames'
    // reports above included), so a window's CPU per thread is the sum of the reports that end in it.
    static const int thread_every = [] {
        const char* v = std::getenv("RADICAL_THREAD_CPU_EVERY");
        return v ? std::max(0, std::atoi(v)) : 0;
    }();
    if (thread_every > 0 && frame > 0 && frame % thread_every == 0) {
        const std::string threads = platform::thread_report(16);
        if (!threads.empty()) RLOG("stats", "frame %d: %s", frame, threads.c_str());
    }
    g_last_gc_used = gc_used;
    collect_gpu_timings(false);
    profile_window_frame(frame, ms);  // before profile::frame_end, which drops the frame's per-counter shares
    profile::frame_end(frame, ms);
    DrawFrame t = draw_totals();
    g_draw_window.push_back({t.draw_mesh - g_draw_last.draw_mesh, t.draw_mesh_now - g_draw_last.draw_mesh_now,
                             t.device_draws - g_draw_last.device_draws, t.buffer_writes - g_draw_last.buffer_writes,
                             t.buffer_write_bytes - g_draw_last.buffer_write_bytes, t.batches - g_draw_last.batches,
                             t.batched_draws - g_draw_last.batched_draws});
    g_draw_last = t;
    // The texture pack's figures are taken every frame, so each row counts that frame alone.
    const render::texture_pack::FrameFigures tp = render::texture_pack::take_frame();
    const audio::FrameFigures au = audio::take_frame();
    g_recorded_frames++;
    if (tp.loads > 0) {
        g_load_counts.push_back(float(tp.loads));
        g_load_ms.push_back(float(tp.load_seconds * 1000));
    }
    {
        const DrawFrame& d = g_draw_window.back();
        uint32_t counts[frame_counts::kKinds];
        frame_counts::take(counts);
        const float row[] = {float(frame), ms, frame_ms, float(profile::frame_excluded_seconds() * 1000.0), float(g_trim_seconds * 1000), float(d.draw_mesh), float(d.device_draws),
                             float(counts[frame_counts::FixedSteps]), float(counts[frame_counts::Instantiated]),
                             float(counts[frame_counts::ObjectsLoaded]),
                             float(mib(double(tp.resident))), float(mib(double(tp.in_flight))), float(tp.drawn),
                             float(tp.loads), float(tp.evictions), float(tp.waits), float(tp.load_seconds * 1000),
                             float(tp.wait_seconds * 1000), float(tp.redirected), float(tp.from_source),
                             float(tp.main_loads), float(tp.preload_hits), float(tp.preload_waits),
                             float(tp.main_load_seconds * 1000), float(tp.preload_wait_seconds * 1000),
                             float(tp.preload_queued), float(tp.preloaded), float(tp.preload_wasted),
                             float(tp.preload_cancelled), float(tp.worker_seconds * 1000),
                             float(mib(double(tp.prepared_bytes))), float(tp.main_read_seconds * 1000),
                             float(tp.main_hash_seconds * 1000), float(tp.main_decode_seconds * 1000),
                             float(tp.worker_read_seconds * 1000), float(tp.worker_hash_seconds * 1000),
                             float(tp.worker_decode_seconds * 1000), float(tp.main_open_seconds * 1000),
                             float(tp.worker_open_seconds * 1000), float(tp.worker_gated_seconds * 1000),
                             float(tp.hints), float(tp.preload_promoted),
                             float(au.plays), float(au.clip_reads), float(au.opens), float(au.main_seconds * 1000),
                             float(au.start_seconds * 1000), float(au.read_seconds * 1000),
                             float(au.open_seconds * 1000), float(au.file_seconds * 1000), float(au.worker_reads),
                             float(au.worker_opens), float(au.worker_seconds * 1000), float(au.starts),
                             float(au.start_delay_max * 1000), float(au.waiting), float(au.primes),
                             float(au.out_gaps), float(au.out_gap_seconds * 1000), float(au.mix_max_seconds * 1000),
                             float(au.mix_seconds * 1000), 0.0f};
        static_assert(sizeof row / sizeof row[0] == kBaseColumns, "a value for every column");
        record(row, kBaseColumns);
        g_trim_seconds = 0;
    }
    for (int f : kStartupFrames)
        if (frame == f) {
            RLOG("stats", "start-up: frame %d ended %.0f ms after the process started", frame, platform::process_age_ms());
            serialize::log_descriptor_stats(("frame " + std::to_string(frame) + " end").c_str());
#ifdef __vita__
            {
                const gfx::gxm::ShaderCacheStats sc = gfx::gxm::shader_cache_stats();
                RLOG("shacccg",
                     "shader cache at frame %d end: %llu precompiled, %llu runtime cache, %llu compiled at run time "
                     "(%llu misses); libshacccg.suprx %s",
                     frame, (unsigned long long)sc.precompiled_hits, (unsigned long long)sc.runtime_cache_hits,
                     (unsigned long long)sc.runtime_compiles, (unsigned long long)sc.misses,
                     sc.compiler_loaded ? "loaded" : "not loaded");
            }
#endif
            profile::log(("frame " + std::to_string(frame) + " end").c_str());
            if (frame == 0) serialize::BlockCache::shrink_after_startup();
        }
    serialize::BlockCache::end_shared_frame();
    serialize::Bundle::end_frame_boost();
    if (g_window_first < 0) g_window_first = frame;
    g_window.push_back(ms);
    if (frame >= kSkipFrames) g_all.push_back(ms);
    if (int(g_window.size()) < kWindow) return;
    std::vector<float> w = g_window;
    float p50 = quantile(w, 0.5), p99 = quantile(w, 0.99), mx = *std::max_element(w.begin(), w.end());
    RLOG("stats", "frames %d-%d: work p50 %.2f p99 %.2f max %.2f ms", g_window_first, frame, p50, p99, mx);
    log_draws(g_window_first, frame);
    const std::string tag = "frame " + std::to_string(frame);
    if (periodic_full_memory_log()) log_memory(tag.c_str());
    else log_memory_light(tag.c_str());
    render::texture_pack::log_window(g_window_first, frame);
    g_window.clear();
    g_window_first = -1;
}

void run_end() {
    std::vector<float> w = g_all;
    if (!w.empty()) {
        float p50 = quantile(w, 0.5), p90 = quantile(w, 0.9), p99 = quantile(w, 0.99);
        float mx = *std::max_element(w.begin(), w.end());
        RLOG("stats", "run (frames %d on, %zu frames): work p50 %.2f p90 %.2f p99 %.2f max %.2f ms", kSkipFrames,
             w.size(), p50, p90, p99, mx);
    }
    // Where the CPU went over the run, by thread (the PS Vita only): with each one's priority and cores.
    const std::string threads = platform::thread_report(16);
    if (!threads.empty()) RLOG("stats", "run: %s", threads.c_str());
    log_memory("end of run");
    render::texture_pack::log_run_end();
    render::texture_subst::log_run_end();
    {
        const particles::MulticamCacheStats ps = particles::multicam_cache_stats();
        if (ps.hits > 0 || ps.misses > 0) {
            RLOG("particles",
                 "multicam geometry cache: %llu hits, %llu misses (%llu batch hits, %llu quads saved, %llu mesh particles saved)",
                 (unsigned long long)ps.hits, (unsigned long long)ps.misses, (unsigned long long)ps.batch_hits,
                 (unsigned long long)ps.quads_saved, (unsigned long long)ps.mesh_particles_saved);
        }
    }
#ifdef __vita__
    {
        const gfx::gxm::ShaderCacheStats sc = gfx::gxm::shader_cache_stats();
        RLOG("shacccg",
             "shader cache at end of run: %llu precompiled, %llu runtime cache, %llu compiled at run time "
             "(%llu misses); libshacccg.suprx %s",
             (unsigned long long)sc.precompiled_hits, (unsigned long long)sc.runtime_cache_hits,
             (unsigned long long)sc.runtime_compiles, (unsigned long long)sc.misses,
             sc.compiler_loaded ? "loaded" : "not loaded");
    }
#endif
    end_record();
}

void flush() {
    g_record.flush(/*wait=*/true);
}

void set_frames_file(const std::string& path) {
    g_frames_path = path;
    const size_t slash = path.find_last_of("/\\");
    gfx::gpu_cost::set_output_folder(slash == std::string::npos ? std::string() : path.substr(0, slash));
}

void set_frames_enabled(bool enabled) { g_frames_enabled = enabled; }
bool frames_enabled() { return g_frames_enabled; }

void set_host_frame_begin(std::function<void(int)> begin) { g_host_frame_begin = std::move(begin); }

void frame_begin(int frame) {
    profile::frame_begin();
    if (g_host_frame_begin) g_host_frame_begin(frame);
}

void set_host_columns(std::vector<std::string> names, std::function<void(std::vector<float>&)> values) {
    g_host_names = std::move(names);
    g_host_values = std::move(values);
}

}  // namespace radical::player::stats
