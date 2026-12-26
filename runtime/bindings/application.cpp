// Application, QualitySettings, Time and Debug output. Screen and Cursor are in screen.cpp.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "assets/assets.h"
#include "assets/settings.h"
#include "bindings/marshal.h"
#include "core/language.h"
#include "core/log.h"
#include "core/platform.h"
#include "gfx/device.h"
#include "player/player.h"
#include "player/screen.h"
#include "player/timing.h"
#include "render/lighting.h"
#include "render/objects.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"

using namespace radical;
using managed::ManagedSpanWrapper;
using player::state;

namespace {

struct RationalTime {
    int64_t count;
    uint32_t numerator, denominator;
};

}  // namespace

// --- Application -------------------------------------------------------------------------

// Older players return strings directly. Their reported version must match the installed data.
RADICAL_ICALL("UnityEngine.Application::get_unityVersion()", Il2CppString*, application_version_direct, ()) {
    auto* file = assets::is_open() ? assets::db().file("globalgamemanagers") : nullptr;
    return il2cpp::il2cpp_string_new(file ? file->unity_version().c_str() : "");
}

RADICAL_ICALL("UnityEngine.Application::get_persistentDataPath()", Il2CppString*, application_persistent_direct, ()) {
    return il2cpp::il2cpp_string_new(state.persistent_data_path.c_str());
}

RADICAL_ICALL("UnityEngine.Application::get_dataPath()", Il2CppString*, application_data_direct, ()) {
    return il2cpp::il2cpp_string_new(state.data_path.c_str());
}

RADICAL_ICALL("UnityEngine.Application::get_streamingAssetsPath()", Il2CppString*, application_streaming_direct, ()) {
    return il2cpp::il2cpp_string_new(state.streaming_assets_path.c_str());
}

RADICAL_ICALL("UnityEngine.Application::get_temporaryCachePath()", Il2CppString*, application_temp_direct, ()) {
    return il2cpp::il2cpp_string_new(state.temporary_cache_path.c_str());
}

RADICAL_ICALL("UnityEngine.Application::get_platform()", int32_t, application_get_platform, ()) {
    return state.platform;
}

RADICAL_ICALL("UnityEngine.Application::get_isPlaying()", bool, application_get_is_playing, ()) { return true; }

RADICAL_ICALL("UnityEngine.Application::get_isFocused()", bool, application_get_is_focused, ()) {
    return screen::focused();
}

RADICAL_ICALL("UnityEngine.Application::get_isEditor()", bool, application_get_is_editor, ()) { return false; }

RADICAL_ICALL("UnityEngine.Application::get_isBatchMode()", bool, application_get_is_batch_mode, ()) { return false; }

namespace {
bool g_run_in_background_override = false;
bool g_run_in_background = false;
int32_t g_shadow_quality = 2;  // ShadowQuality.All
float g_capture_delta_time = 0.0f;
}  // namespace

RADICAL_ICALL("UnityEngine.Application::get_runInBackground()", bool, application_get_run_in_background, ()) {
    return g_run_in_background_override ? g_run_in_background : assets::settings().run_in_background;
}

RADICAL_ICALL("UnityEngine.Application::set_runInBackground(System.Boolean)", void, application_set_run_in_background,
              (bool value)) {
    g_run_in_background_override = true;
    g_run_in_background = value;
}

RADICAL_ICALL("UnityEngine.Application::HasProLicense()", bool, application_has_pro_license, ()) { return true; }

// The user's language, as Unity's players report it (core/language.h). RADICAL_SYSTEM_LANGUAGE=<SystemLanguage name>
// overrides the platform value for deterministic test runs.
RADICAL_ICALL("UnityEngine.Application::get_systemLanguage()", int32_t, application_get_system_language, ()) {
    const language::SystemLanguage plat = static_cast<language::SystemLanguage>(platform::system_language());
    bool overridden = false, invalid = false;
    const language::SystemLanguage eff = language::resolve_system_language(plat, &overridden, &invalid);
    static LogOnceFlag logged;
    if (log_once_claim(logged)) {
        if (overridden) {
            RLOG("app", "Application.systemLanguage = %s (RADICAL_SYSTEM_LANGUAGE override; platform=%s)",
                 language::name(eff), language::name(plat));
        } else if (invalid) {
            const char* raw = std::getenv("RADICAL_SYSTEM_LANGUAGE");
            RWARN("app", "RADICAL_SYSTEM_LANGUAGE='%s' is not a Unity SystemLanguage name; using platform %s",
                  raw ? raw : "", language::name(plat));
        } else {
            RLOG("app", "Application.systemLanguage = %s (platform)", language::name(eff));
        }
    }
    return int32_t(eff);
}

RADICAL_ICALL("UnityEngine.Application::get_unityVersion_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              application_get_unity_version, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, "6000.0.60f1");
}

// Not in T2D's binary (nothing there reads them); from PlayerSettings for games that do.
RADICAL_ICALL("UnityEngine.Application::get_productName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              application_get_product_name, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, state.product_name);
}

RADICAL_ICALL("UnityEngine.Application::get_companyName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              application_get_company_name, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, state.company_name);
}

RADICAL_ICALL("UnityEngine.Application::get_dataPath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              application_get_data_path, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, state.data_path);
}

RADICAL_ICALL("UnityEngine.Application::get_persistentDataPath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              application_get_persistent_data_path, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, state.persistent_data_path);
}

RADICAL_ICALL("UnityEngine.Application::get_temporaryCachePath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              application_get_temporary_cache_path, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, state.temporary_cache_path);
}

RADICAL_ICALL("UnityEngine.Application::get_streamingAssetsPath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              application_get_streaming_assets_path, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, state.streaming_assets_path);
}

RADICAL_ICALL("UnityEngine.Application::get_targetFrameRate()", int32_t, application_get_target_frame_rate, ()) {
    return state.target_frame_rate;
}

RADICAL_ICALL("UnityEngine.Application::set_targetFrameRate(System.Int32)", void, application_set_target_frame_rate,
              (int32_t value)) {
    RLOG("app", "Application.targetFrameRate = %d", value);
    state.target_frame_rate = value;
}

namespace {
struct StackText {
    std::string text;
};
void quit_frame(const Il2CppStackFrameInfo* info, void* user) {
    if (info->method) static_cast<StackText*>(user)->text = "    at " + managed::method_short_name(info->method) + "\n" +
                                                             static_cast<StackText*>(user)->text;
}
}  // namespace

RADICAL_ICALL("UnityEngine.Application::Quit(System.Int32)", void, application_quit, (int32_t code)) {
    StackText st;
    if (il2cpp::il2cpp_current_thread_walk_frame_stack) il2cpp::il2cpp_current_thread_walk_frame_stack(quit_frame, &st);
    RWARN("app", "Application.Quit(%d) [%s]\n%s", code, icalls::current_phase().c_str(), st.text.c_str());
    if (!state.quit_requested) state.quit_stack = "  in [" + icalls::current_phase() + "]\n" + st.text;
    state.quit_requested = true;
    state.quit_code = code;
}

// --- QualitySettings -----------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.QualitySettings::get_names()", Il2CppArray*, quality_names, ()) {
    std::vector<std::string> names;
    for (const auto& level : assets::settings().quality_levels) names.push_back(level.name);
    return bindings::string_array(names);
}

RADICAL_ICALL("UnityEngine.QualitySettings::GetQualityLevel()", int32_t, quality_get_level, ()) {
    return assets::settings().quality_level;
}

RADICAL_ICALL("UnityEngine.QualitySettings::SetQualityLevel(System.Int32,System.Boolean)", void, quality_set_level,
              (int32_t index, bool /*apply_expensive_changes*/)) {
    // These settings apply even when expensive changes are disabled.
    const auto previous_filtering = assets::settings().anisotropic_filtering;
    if (!assets::select_quality(index, state.vsync_count, render::pixel_light_count())) return;
    const auto& s = assets::settings();
    if (previous_filtering != s.anisotropic_filtering) render::bump_texture_state_generation();
    state.vsync_count = s.vsync_count;
    render::set_pixel_light_count(s.pixel_light_count);
    RLOG("app", "QualitySettings level %d '%s', vSyncCount %d, pixelLightCount %d", s.quality_level,
         s.quality_name.c_str(), state.vsync_count, render::pixel_light_count());
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_anisotropicFiltering()", int32_t, quality_get_anisotropic, ()) {
    return assets::settings().anisotropic_filtering;
}

RADICAL_ICALL("UnityEngine.QualitySettings::set_anisotropicFiltering(UnityEngine.AnisotropicFiltering)", void,
              quality_set_anisotropic, (int32_t mode)) {
    const auto previous = assets::settings().anisotropic_filtering;
    assets::set_anisotropic_filtering(mode);
    if (previous != assets::settings().anisotropic_filtering) render::bump_texture_state_generation();
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_shadowDistance()", float, quality_get_shadow_distance, ()) {
    return assets::settings().shadow_distance;
}

RADICAL_ICALL("UnityEngine.QualitySettings::set_shadowDistance(System.Single)", void, quality_set_shadow_distance,
              (float value)) {
    assets::set_shadow_distance(value);
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_shadowCascades()", int32_t, quality_get_cascades, ()) {
    return assets::settings().cascades.count;
}

RADICAL_ICALL("UnityEngine.QualitySettings::set_shadowCascades(System.Int32)", void, quality_set_cascades,
              (int32_t count)) {
    auto value = assets::settings().cascades;
    value.count = count >= 4 ? 4 : count >= 2 ? 2 : 1;
    assets::set_shadow_cascades(value);
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_shadowProjection()", int32_t, quality_get_projection, ()) {
    return assets::settings().cascades.projection;
}

RADICAL_ICALL("UnityEngine.QualitySettings::set_shadowProjection(UnityEngine.ShadowProjection)", void,
              quality_set_projection, (int32_t mode)) {
    auto value = assets::settings().cascades;
    value.projection = std::clamp(mode, 0, 1);
    assets::set_shadow_cascades(value);
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_shadowResolution()", int32_t, quality_get_shadow_resolution, ()) {
    return assets::settings().cascades.resolution;
}

RADICAL_ICALL("UnityEngine.QualitySettings::set_shadowResolution(UnityEngine.ShadowResolution)", void,
              quality_set_shadow_resolution, (int32_t mode)) {
    auto value = assets::settings().cascades;
    value.resolution = std::clamp(mode, 0, 3);
    assets::set_shadow_cascades(value);
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_shadowCascade2Split()", float, quality_get_split2, ()) {
    return assets::settings().cascades.split2;
}

RADICAL_ICALL("UnityEngine.QualitySettings::set_shadowCascade2Split(System.Single)", void, quality_set_split2,
              (float split)) {
    auto value = assets::settings().cascades;
    value.split2 = std::clamp(split, 0.0f, 1.0f);
    assets::set_shadow_cascades(value);
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_shadowCascade4Split_Injected(UnityEngine.Vector3&)", void,
              quality_get_split4, (Vector3* out)) {
    const auto& split = assets::settings().cascades.split4;
    *out = {split.x, split.y, split.z};
}

RADICAL_ICALL("UnityEngine.QualitySettings::set_shadowCascade4Split_Injected(UnityEngine.Vector3&)", void,
              quality_set_split4, (const Vector3* split)) {
    auto value = assets::settings().cascades;
    value.split4 = {std::clamp(split->x, 0.0f, 1.0f), std::clamp(split->y, 0.0f, 1.0f),
                    std::clamp(split->z, 0.0f, 1.0f)};
    assets::set_shadow_cascades(value);
}

RADICAL_ICALL("UnityEngine.QualitySettings::set_vSyncCount(System.Int32)", void, quality_set_vsync_count, (int32_t value)) {
    RLOG("app", "QualitySettings.vSyncCount = %d", value);
    state.vsync_count = value;
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_activeColorSpace()", int32_t, quality_get_active_color_space, ()) {
    return state.active_color_space;  // PlayerSettings.m_ActiveColorSpace
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_vSyncCount()", int32_t, quality_get_vsync_count, ()) {
    return state.vsync_count;
}

RADICAL_ICALL("UnityEngine.QualitySettings::get_shadows()", int32_t, quality_get_shadows, ()) {
    return g_shadow_quality;
}

RADICAL_ICALL("UnityEngine.QualitySettings::set_shadows(UnityEngine.ShadowQuality)", void, quality_set_shadows,
              (int32_t value)) {
    g_shadow_quality = std::clamp(value, 0, 2);
}

// --- Time --------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Time::get_deltaTime()", float, time_get_delta_time, ()) {
    return state.in_fixed_update ? state.fixed_step_delta_time : state.delta_time;
}

RADICAL_ICALL("UnityEngine.Time::get_smoothDeltaTime()", float, time_get_smooth_delta_time, ()) {
    return state.smooth_delta_time;
}

RADICAL_ICALL("UnityEngine.Time::get_unscaledDeltaTime()", float, time_get_unscaled_delta_time, ()) {
    return state.unscaled_delta_time;
}

RADICAL_ICALL("UnityEngine.Time::get_fixedDeltaTime()", float, time_get_fixed_delta_time, ()) {
    return state.fixed_delta_time;
}

RADICAL_ICALL("UnityEngine.Time::get_fixedUnscaledDeltaTime()", float, time_get_fixed_unscaled_delta_time, ()) {
    return state.in_fixed_update ? state.fixed_step_delta_time : state.fixed_delta_time;
}

RADICAL_ICALL("UnityEngine.Time::set_fixedDeltaTime(System.Single)", void, time_set_fixed_delta_time, (float value)) {
    // Kept positive so the FixedUpdate catch-up loop always advances (Unity's floor is 0.0001 s).
    if (!(value == value)) {
        RWARN("time", "Time.fixedDeltaTime = NaN ignored");
        return;
    }
    if (value < 0.0001f) {
        RWARN("time", "Time.fixedDeltaTime = %g raised to 0.0001", double(value));
        value = 0.0001f;
    }
    player::timing::set_fixed_delta_time(value);
}

RADICAL_ICALL("UnityEngine.Time::get_maximumDeltaTime()", float, time_get_maximum_delta_time, ()) {
    return state.maximum_delta_time;
}

RADICAL_ICALL("UnityEngine.Time::set_maximumDeltaTime(System.Single)", void, time_set_maximum_delta_time, (float value)) {
    // Unity raises a value below fixedDeltaTime to it (tests/conformance time-50: 0.01 at a 1/60 step reads 1/60).
    if (!(value == value)) {
        RWARN("time", "Time.maximumDeltaTime = NaN ignored");
        return;
    }
    state.maximum_delta_time = std::max(value, state.fixed_delta_time);
}

// True while FixedUpdate (and the physics callbacks of its step) runs.
RADICAL_ICALL("UnityEngine.Time::get_inFixedTimeStep()", bool, time_get_in_fixed_time_step, ()) {
    return state.in_fixed_update;
}

RADICAL_ICALL("UnityEngine.Time::get_timeScale()", float, time_get_time_scale, ()) { return state.time_scale; }

RADICAL_ICALL("UnityEngine.Time::set_timeScale(System.Single)", void, time_set_time_scale, (float value)) {
    if (!(value >= 0.0f && value <= 100.0f)) {  // Unity: out of range is an error, and ignored
        RERROR("time", "Time.timeScale = %g is out of range (0..100): ignored", double(value));
        return;
    }
    state.time_scale = value;
}

RADICAL_ICALL("UnityEngine.Time::get_frameCount()", int32_t, time_get_frame_count, ()) { return state.frame_count; }

RADICAL_ICALL("UnityEngine.Time::get_renderedFrameCount()", int32_t, time_get_rendered_frame_count, ()) {
    return state.frame_count;
}

RADICAL_ICALL("UnityEngine.Time::get_captureDeltaTime()", float, time_get_capture_delta_time, ()) {
    return g_capture_delta_time;
}

RADICAL_ICALL("UnityEngine.Time::set_captureDeltaTime(System.Single)", void, time_set_capture_delta_time,
              (float value)) {
    if (std::isfinite(value)) g_capture_delta_time = std::max(0.0f, value);
}

RADICAL_ICALL("UnityEngine.Time::get_time()", float, time_get_time, ()) {
    return float(state.in_fixed_update ? state.fixed_time : state.time);
}

// Time.fixedTime: the time the latest FixedUpdate started (scaled, seconds since start-up).
RADICAL_ICALL("UnityEngine.Time::get_fixedTime()", float, time_get_fixed_time, ()) { return float(state.fixed_time); }

RADICAL_ICALL("UnityEngine.Time::get_fixedTimeAsDouble()", double, time_get_fixed_time_double, ()) {
    return state.fixed_time;
}

RADICAL_ICALL("UnityEngine.Time::get_timeSinceLevelLoad()", float, time_get_time_since_level_load, ()) {
    return float((state.in_fixed_update ? state.fixed_time : state.time) - state.level_load_time);
}

RADICAL_ICALL("UnityEngine.Time::get_timeSinceLevelLoadAsDouble()", double, time_get_time_since_level_load_double, ()) {
    return (state.in_fixed_update ? state.fixed_time : state.time) - state.level_load_time;
}

RADICAL_ICALL("UnityEngine.Time::get_unscaledTime()", float, time_get_unscaled_time, ()) {
    return float(state.unscaled_time);
}

RADICAL_ICALL("UnityEngine.Time::get_timeAsDouble()", double, time_get_time_double, ()) {
    return state.in_fixed_update ? state.fixed_time : state.time;
}

RADICAL_ICALL("UnityEngine.Time::get_unscaledTimeAsDouble()", double, time_get_unscaled_time_double, ()) {
    return state.unscaled_time;
}

RADICAL_ICALL("UnityEngine.Time::get_realtimeSinceStartup()", float, time_get_realtime_since_startup, ()) {
    return float(state.realtime_since_startup());
}

RADICAL_ICALL("UnityEngine.Time::get_realtimeSinceStartupAsDouble()", double, time_get_realtime_since_startup_double, ()) {
    return state.realtime_since_startup();
}

RADICAL_ICALL("UnityEngine.Time::get_timeAsRational_Injected(Unity.IntegerTime.RationalTime&)", void,
              time_get_time_as_rational, (RationalTime* ret)) {
    // Unity's default tick rate (RationalTime.TicksPerSecond.k_DefaultTicksPerSecond).
    // Game time holds whole ticks (timing.h).
    const uint32_t ticks = uint32_t(player::timing::kTicksPerSecond);
    double t = state.in_fixed_update ? state.fixed_time : state.time;
    *ret = {std::llround(t * ticks), ticks, 1};
}

// --- Debug output ------------------------------------------------------------------------

static void debug_message(int32_t type, const std::string& text) {
    // LogType: Error 0, Assert 1, Warning 2, Log 3, Exception 4.
    if (type == 0 || type == 1 || type == 4) RERROR("Debug", "%s", text.c_str());
    else if (type == 2) RWARN("Debug", "%s", text.c_str());
    else RLOG("Debug", "%s", text.c_str());
    managed::send_log_callback(text, std::string(), type);
}

RADICAL_ICALL("UnityEngine.DebugLogHandler::Internal_Log_Injected(UnityEngine.LogType,UnityEngine.LogOption,UnityEngine.Bindings.ManagedSpanWrapper&,System.IntPtr)",
              void, debug_internal_log, (int32_t type, int32_t option, ManagedSpanWrapper* msg, intptr_t context)) {
    debug_message(type, managed::to_utf8(msg));
}

RADICAL_ICALL("UnityEngine.DebugLogHandler::Internal_Log(UnityEngine.LogType,UnityEngine.LogOption,System.String,UnityEngine.Object)",
              void, debug_log_direct, (int32_t type, int32_t option, Il2CppString* msg, Il2CppObject* context)) {
    debug_message(type, managed::to_utf8(msg));
}

RADICAL_ICALL("UnityEngine.DebugLogHandler::Internal_LogException_Injected(System.Exception,System.IntPtr)", void,
              debug_internal_log_exception, (Il2CppException* exception, intptr_t context)) {
    char message[4096] = {0};
    if (exception) il2cpp::il2cpp_format_exception(exception, message, sizeof message);
    std::string trace = managed::exception_stack_trace(exception);
    RERROR("Debug", "LogException [%s]: %s\n%s", icalls::current_phase().c_str(), message, trace.c_str());
    managed::send_log_callback(managed::exception_log_condition(message), trace, 4);
}

RADICAL_ICALL("UnityEngine.DebugLogHandler::Internal_LogException(System.Exception,UnityEngine.Object)", void,
              debug_internal_log_exception_direct, (Il2CppException* exception, Il2CppObject* context)) {
    debug_internal_log_exception(exception, managed::cached_ptr(context));
}

RADICAL_ICALL("UnityEngine.Application::SetLogCallbackDefined(System.Boolean)", void, application_set_log_callback_defined,
              (bool defined)) {
    managed::set_log_callback_defined(defined);
}

RADICAL_ICALL("UnityEngine.Debug::get_isDebugBuild()", bool, debug_get_is_debug_build, ()) { return false; }

RADICAL_ICALL(
    "UnityEngine.Debug::DrawLine_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Color&,System.Single,System.Boolean)",
    void, debug_draw_line,
    (const Vector3* /*start*/, const Vector3* /*end*/, const Color* /*color*/, float /*duration*/,
     bool /*depth_test*/)) {}

RADICAL_ICALL("UnityEngine.Debug::ExtractStackTraceNoAlloc(System.Byte*,System.Int32,System.String)", int32_t,
              debug_extract_stack_trace_no_alloc,
              (uint8_t* buffer, int32_t buffer_max, Il2CppString* /*project_folder*/)) {
    if (!buffer || buffer_max <= 0 || !il2cpp::il2cpp_current_thread_walk_frame_stack) return 0;
    StackText st;
    il2cpp::il2cpp_current_thread_walk_frame_stack(quit_frame, &st);
    if (st.text.empty()) {
        buffer[0] = '\0';
        return 0;
    }
    const size_t n = std::min(st.text.size(), size_t(buffer_max - 1));
    std::memcpy(buffer, st.text.data(), n);
    buffer[n] = '\0';
    return int32_t(n);
}

RADICAL_ICALL("UnityEngine.UnityLogWriter::WriteStringToUnityLogImpl(System.String)", void,
              unity_log_writer_write_string, (Il2CppString* s)) {
    if (!s) return;
    std::string text = managed::to_utf8(s);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (!text.empty()) RLOG("Debug", "%s", text.c_str());
}

// --- SystemInfo: the device and OS (the graphics capabilities are in system_info.cpp) ------

// Radical does not collect device IDs. Both Unity generations define SystemInfo.unsupportedIdentifier.
constexpr char kUnsupportedIdentifier[] = "n/a";

RADICAL_ICALL("UnityEngine.SystemInfo::GetDeviceUniqueIdentifier()", Il2CppString*, system_info_identifier_direct, ()) {
    return il2cpp::il2cpp_string_new(kUnsupportedIdentifier);
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetDeviceUniqueIdentifier_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, system_info_identifier, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, kUnsupportedIdentifier);
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetDeviceModel_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              system_info_get_device_model, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, "Radical PC");
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetDeviceModel()", Il2CppString*, system_info_get_device_model_direct, ()) {
    return il2cpp::il2cpp_string_new("Radical PC");
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetDeviceName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              system_info_get_device_name, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, "Radical");
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetDeviceName()", Il2CppString*, system_info_get_device_name_direct, ()) {
    return il2cpp::il2cpp_string_new("Radical");
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetProcessorType()", Il2CppString*, system_info_get_processor_type, ()) {
    return il2cpp::il2cpp_string_new("Radical CPU");
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetProcessorFrequencyMHz()", int32_t, system_info_get_processor_freq_mhz, ()) {
    return 2400;
}

RADICAL_ICALL("UnityEngine.SystemInfo::SupportsAudio()", bool, system_info_supports_audio, ()) { return true; }

RADICAL_ICALL("UnityEngine.SystemInfo::GetOperatingSystem_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              system_info_get_os, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, "Windows");
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetOperatingSystem()", Il2CppString*, system_info_get_os_direct, ()) {
    return il2cpp::il2cpp_string_new("Windows");
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetOperatingSystemFamily()", int32_t, system_info_get_os_family, ()) {
    return 2;  // OperatingSystemFamily.Windows
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetDeviceType()", int32_t, system_info_get_device_type, ()) {
    return 3;  // DeviceType.Desktop
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetProcessorCount()", int32_t, system_info_get_processor_count, ()) {
    return 4;
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetPhysicalMemoryMB()", int32_t, system_info_get_memory_mb, ()) {
    return 4096;
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsMemorySize()", int32_t, system_info_get_gpu_memory_mb, ()) {
    return 2048;
}

