// PS Vita host verification for Radical's clean-room dn2cpp + upstream bdwgc runtime.
// Boots UnityBridgeTest via the Radical il2cpp_api.h C ABI on a VM-attributed thread,
// verifies icall binding, m_CachedPtr layout, managed invocation, Boehm GC collection,
// and managed exception propagation, and writes results to ux0:data/radical-il2cpp-test/log.txt.
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include "dn2cpp_radical.h"

extern "C" {
unsigned int _newlib_heap_size_user = RADICAL_HEAP_MB * 1024 * 1024;
void* __stack_base__ = nullptr;

// From dn2cpp_radical.cpp (RADICAL_IL2CPP_FUNCTIONS C ABI)
int il2cpp_init(const char* domain_name);
void il2cpp_add_internal_call(const char* name, void (*method)());
void* il2cpp_domain_get();
const void** il2cpp_domain_get_assemblies(const void* domain, size_t* size);
const void* il2cpp_assembly_get_image(const void* assembly);
const char* il2cpp_image_get_name(const void* image);
void* il2cpp_class_from_name(const void* image, const char* ns, const char* name);
void* il2cpp_class_get_field_from_name(void* klass, const char* name);
size_t il2cpp_field_get_offset(void* field);
const void* il2cpp_class_get_method_from_name(void* klass, const char* name, int argc);
void* il2cpp_object_new(const void* klass);
void* il2cpp_runtime_invoke(const void* method, void* obj, void** params, void** exc);
void* il2cpp_object_unbox(void* obj);
int32_t il2cpp_string_length(void* str);
const uint16_t* il2cpp_string_chars(void* str);
void il2cpp_format_exception(const void* ex, char* message, int message_size);
void il2cpp_gc_collect(int max_generations);
int64_t il2cpp_gc_get_heap_size();
int64_t il2cpp_gc_get_used_size();
}

namespace {

SceUID g_log_fd = -1;
int g_icall_hits = 0;
char g_report[1024] = {};

void log_open() {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/radical-il2cpp-test", 0777);
    g_log_fd = sceIoOpen("ux0:data/radical-il2cpp-test/log.txt",
                         SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
}

void logf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n > static_cast<int>(sizeof(buf) - 2)) n = static_cast<int>(sizeof(buf) - 2);
    buf[n++] = '\n';
    buf[n] = '\0';
    sceClibPrintf("%s", buf);
    if (g_log_fd >= 0) sceIoWrite(g_log_fd, buf, static_cast<SceSize>(n));
}

void log_close() {
    if (g_log_fd >= 0) {
        sceIoClose(g_log_fd);
        g_log_fd = -1;
    }
}

int32_t icall_native_add(int32_t a, int32_t b) {
    ++g_icall_hits;
    return a * 2 + b;
}

void icall_native_report(void* msg) {
    ++g_icall_hits;
    if (!msg) return;
    int32_t len = il2cpp_string_length(msg);
    const uint16_t* chars = il2cpp_string_chars(msg);
    int32_t n = len < static_cast<int32_t>(sizeof(g_report) - 1) ? len : static_cast<int32_t>(sizeof(g_report) - 1);
    for (int32_t i = 0; i < n; ++i) g_report[i] = static_cast<char>(chars[i] & 0x7F);
    g_report[n] = '\0';
}

void* find_class_any(const char* ns, const char* name) {
    size_t count = 0;
    const void** asms = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &count);
    for (size_t i = 0; i < count; ++i) {
        const void* img = il2cpp_assembly_get_image(asms[i]);
        if (void* k = il2cpp_class_from_name(img, ns, name)) return k;
    }
    return nullptr;
}

void* run_managed_test(void*) {
    SceKernelThreadInfo ti{};
    ti.size = sizeof(ti);
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti) >= 0) {
        __stack_base__ = reinterpret_cast<uint8_t*>(ti.stack) + ti.stackSize;
    }

    logf("VITA_DN2CPP: il2cpp_init start");
    if (!il2cpp_init("RadicalVitaDn2CppTest")) {
        logf("FAIL: il2cpp_init returned 0");
        return nullptr;
    }
    logf("VITA_DN2CPP: il2cpp_init ok");

    il2cpp_add_internal_call("UnityEngine.Debug::NativeAdd(System.Int32,System.Int32)",
                             reinterpret_cast<void (*)()>(&icall_native_add));
    il2cpp_add_internal_call("UnityEngine.Debug::NativeReport(System.String)",
                             reinterpret_cast<void (*)()>(&icall_native_report));

    void* obj_cls = find_class_any("UnityEngine", "Object");
    void* beh_cls = find_class_any("RadicalBridgeTest", "GameBehaviour");
    if (!obj_cls || !beh_cls) {
        logf("FAIL: missing class obj=%p beh=%p", obj_cls, beh_cls);
        return nullptr;
    }

    void* cached_f = il2cpp_class_get_field_from_name(obj_cls, "m_CachedPtr");
    void* hp_f = il2cpp_class_get_field_from_name(beh_cls, "hp");
    size_t cached_off = cached_f ? il2cpp_field_get_offset(cached_f) : 0;
    size_t hp_off = hp_f ? il2cpp_field_get_offset(hp_f) : 0;
    logf("VITA_DN2CPP: m_CachedPtr=%u hp=%u sizeof(void*)=%u",
         static_cast<unsigned>(cached_off), static_cast<unsigned>(hp_off), static_cast<unsigned>(sizeof(void*)));
    if (cached_off != sizeof(void*) || hp_off == 0) {
        logf("FAIL: unexpected field offsets");
        return nullptr;
    }

    void* inst = il2cpp_object_new(beh_cls);
    intptr_t native_ptr = 0x12345678;
    int32_t hp_val = 42;
    memcpy(static_cast<uint8_t*>(inst) + cached_off, &native_ptr, sizeof(native_ptr));
    memcpy(static_cast<uint8_t*>(inst) + hp_off, &hp_val, sizeof(hp_val));

    const void* awake = il2cpp_class_get_method_from_name(beh_cls, "Awake", 0);
    const void* tick = il2cpp_class_get_method_from_name(beh_cls, "FixedUpdateTick", 1);
    const void* boom = il2cpp_class_get_method_from_name(beh_cls, "ThrowBoom", 0);

    void* exc = nullptr;
    il2cpp_runtime_invoke(awake, inst, nullptr, &exc);
    if (exc) {
        char msg[256] = {};
        il2cpp_format_exception(exc, msg, sizeof(msg));
        logf("FAIL: Awake threw=%s", msg);
        return nullptr;
    }

    int32_t step = 100;
    void* args[1] = {&step};
    void* ret_box = il2cpp_runtime_invoke(tick, inst, args, &exc);
    if (exc || !ret_box) {
        char msg[256] = {};
        if (exc) il2cpp_format_exception(exc, msg, sizeof(msg));
        logf("FAIL: FixedUpdateTick threw=%s ret=%p", msg, ret_box);
        return nullptr;
    }
    int32_t ret_val = *static_cast<int32_t*>(il2cpp_object_unbox(ret_box));

    // Trigger a full Boehm stop-the-world GC collection on PS Vita!
    il2cpp_gc_collect(0);
    int64_t heap_sz = il2cpp_gc_get_heap_size();
    int64_t used_sz = il2cpp_gc_get_used_size();

    // Verify managed exception propagation across il2cpp_runtime_invoke.
    void* boom_exc = nullptr;
    il2cpp_runtime_invoke(boom, inst, nullptr, &boom_exc);
    char exc_msg[256] = {};
    if (boom_exc) il2cpp_format_exception(boom_exc, exc_msg, sizeof(exc_msg));

    logf("VITA_DN2CPP_OK ret=%d report=%s icalls=%d heap=%lld used=%lld exc=%s",
         ret_val, g_report, g_icall_hits, static_cast<long long>(heap_sz), static_cast<long long>(used_sz), exc_msg);
    bool passed = (ret_val == 1195 && strcmp(g_report, "Awake:42") == 0 && g_icall_hits == 2 &&
                   strstr(exc_msg, "boom-from-managed") != nullptr);

    // System.IO.Path over mixed '\' and '/' (the Windows CoreLib's separators). On the Vita a
    // device ("ux0:") roots a path the way a drive ("C:") does on Windows, so both halves are
    // real .NET 11 on Windows's "C:" results, the first with "C:" spelled "ux0:".
    static const char kVitaPathProbe[] =
        "slot0.sav|slot0.sav||save.dat|save.dat|ux0:data\\radical|rubbench-saves|a\\b|\\a|ux0:\\|ux0:|<null>||.sav||"
        "slot0|c|x|ux0:data/radical\\slot0.sav|ux0:data\\x|\\b|a/b|ux0:data/x|ux0:\\data|"
        "ux0:data\\radical\\saves\\slot0.sav|T|T|T|F"
        "#"
        "slot0.sav|slot0.sav||save.dat|save.dat|C:data\\radical|rubbench-saves|a\\b|\\a|C:\\|C:|<null>||.sav||"
        "slot0|c|x|C:data/radical\\slot0.sav|C:data\\x|\\b|a/b|C:data/x|C:\\data|"
        "C:data\\radical\\saves\\slot0.sav|T|T|T|F";
    const void* path_m = il2cpp_class_get_method_from_name(beh_cls, "PathProbe", 0);
    void* path_exc = nullptr;
    g_report[0] = '\0';
    if (path_m) il2cpp_runtime_invoke(path_m, inst, nullptr, &path_exc);
    const bool path_ok = path_m && !path_exc && strcmp(g_report, kVitaPathProbe) == 0;
    // Two lines: the report is longer than logf's buffer holds with a prefix.
    logf("VITA_DN2CPP_PATH %s", path_ok ? "OK" : "FAIL");
    logf("%s", g_report);
    passed = passed && path_ok;
    if (passed) {
        logf("PASS");
    } else {
        logf("FAIL: unexpected result (want ret=1195 report=Awake:42)");
    }
    return reinterpret_cast<void*>(static_cast<uintptr_t>(passed ? 1u : 0u));
}

}  // namespace

int main() {
    log_open();
    logf("HOST radical dn2cpp Vita test host, built " __DATE__ " " __TIME__);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
    pthread_t th;
    if (int rc = pthread_create(&th, &attr, run_managed_test, nullptr)) {
        logf("FAIL: pthread_create rc=%d", rc);
        log_close();
        sceKernelExitProcess(1);
        return 1;
    }
    void* thread_ret = nullptr;
    pthread_join(th, &thread_ret);
    int exit_code = (thread_ret != nullptr) ? 0 : 1;
    log_close();
    sceKernelExitProcess(exit_code);
    return exit_code;
}
