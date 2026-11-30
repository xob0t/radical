#include "scripting/icalls.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>

#include "core/log.h"
#include "core/object.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::icalls {

namespace {

Registration* g_registrations = nullptr;
std::vector<Icall> g_icalls;
std::vector<void*> g_targets;  // per icall: the implementation, or null for stubs
std::vector<const MethodInfo*> g_method_infos;  // per icall
std::string g_phase = "startup";
int g_next_order = 0;
uintptr_t g_game_base = 0, g_game_size = 0;

struct FrameCollector {
    std::string text;
    int count = 0;
};

void collect_frame(const Il2CppStackFrameInfo* info, void* user) {
    auto* fc = static_cast<FrameCollector*>(user);
    if (fc->count++ >= 12 || !info->method) return;
    fc->text += "    at " + managed::method_short_name(info->method) + "\n";
}

std::string managed_stack() {
    if (!il2cpp::il2cpp_current_thread_walk_frame_stack) return "";
    FrameCollector fc;
    il2cpp::il2cpp_current_thread_walk_frame_stack(collect_frame, &fc);
    // The walk reports outermost first; show innermost first like a .NET trace.
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos < fc.text.size()) {
        size_t end = fc.text.find('\n', pos);
        lines.push_back(fc.text.substr(pos, end - pos + 1));
        pos = end + 1;
    }
    std::string out;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) out += *it;
    return out;
}

void note_first_call(Icall& ic, uint64_t return_address) {
    ic.first_order = g_next_order++;
    ic.first_phase = g_phase;
    uintptr_t ra = static_cast<uintptr_t>(return_address);
    ic.first_caller_rva = (ra >= g_game_base && ra < g_game_base + g_game_size) ? ra - g_game_base : ra;
    ic.first_stack = managed_stack();
    RLOG(ic.kind == Kind::Stubbed ? "stub" : "icall", "#%d %s %s [%s] caller %s+0x%llx", ic.first_order,
         ic.kind == Kind::Stubbed ? "STUB" : "impl", ic.name.c_str(), g_phase.c_str(),
         (ra >= g_game_base && ra < g_game_base + g_game_size) ? "GameAssembly" : "abs",
         (unsigned long long)ic.first_caller_rva);
    if (!ic.first_stack.empty()) RLOG(ic.kind == Kind::Stubbed ? "stub" : "icall", "  managed stack:\n%s", ic.first_stack.c_str());
}

bool is_engine_image(const char* name) { return std::strncmp(name, "UnityEngine", 11) == 0; }

#if defined(__arm__)
// AAPCS-VFP: a homogeneous aggregate of one to four floats, or of one to four doubles (nested structs included),
// comes back in s0-s3 or d0-d3. `base` is 4 or 8 once a field has set it.
bool homogeneous_float(Il2CppClass* k, int& base, int& count, int depth) {
    if (depth > 8) return false;
    void* iter = nullptr;
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(k, &iter)) {
        if (il2cpp::il2cpp_field_get_flags(f) & kFieldStatic) continue;
        const Il2CppType* t = il2cpp::il2cpp_field_get_type(f);
        if (il2cpp::il2cpp_type_is_byref(t)) return false;
        int e = il2cpp::il2cpp_type_get_type(t);
        if (e == IL2CPP_TYPE_R4 || e == IL2CPP_TYPE_R8) {
            int b = e == IL2CPP_TYPE_R4 ? 4 : 8;
            if (base && base != b) return false;
            base = b;
            if (++count > 4) return false;
        } else if (e == IL2CPP_TYPE_VALUETYPE || e == IL2CPP_TYPE_GENERICINST) {
            Il2CppClass* fk = il2cpp::il2cpp_class_from_type(t);
            if (!fk || !il2cpp::il2cpp_class_is_valuetype(fk) || il2cpp::il2cpp_class_is_enum(fk)) return false;
            if (!homogeneous_float(fk, base, count, depth + 1)) return false;
        } else {
            return false;
        }
    }
    return true;
}
#endif

// Where a stub's struct result goes. Win64 returns structs of 1, 2, 4 or 8 bytes in RAX, anything else through a
// pointer the caller passes in RCX. 32-bit ARM (AAPCS-VFP) returns a struct of up to 4 bytes in r0 and a homogeneous
// float aggregate in VFP registers, anything else through a pointer the caller passes in r0.
int32_t hidden_return_size(const Il2CppType* ret) {
    if (il2cpp::il2cpp_type_is_byref(ret)) return 0;
    int t = il2cpp::il2cpp_type_get_type(ret);
    if (t != IL2CPP_TYPE_VALUETYPE && t != IL2CPP_TYPE_GENERICINST && t != IL2CPP_TYPE_TYPEDBYREF) return 0;
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(ret);
    if (!k || !il2cpp::il2cpp_class_is_valuetype(k) || il2cpp::il2cpp_class_is_enum(k)) return 0;
    uint32_t align = 0;
    int32_t size = il2cpp::il2cpp_class_value_size(k, &align);
#if defined(__arm__)
    if (size <= 4) return 0;
    int base = 0, count = 0;
    if (homogeneous_float(k, base, count, 0) && count >= 1) return 0;
    return size;
#else
    return (size == 1 || size == 2 || size == 4 || size == 8) ? 0 : size;
#endif
}

bool constructs_engine_object(const MethodInfo* m) {
    if (il2cpp::il2cpp_method_is_instance(m) || il2cpp::il2cpp_method_get_param_count(m) == 0) return false;
    if (!std::strstr(il2cpp::il2cpp_method_get_name(m), "Create")) return false;
    const Il2CppType* p0 = il2cpp::il2cpp_method_get_param(m, 0);
    if (il2cpp::il2cpp_type_is_byref(p0) || il2cpp::il2cpp_type_get_type(p0) != IL2CPP_TYPE_CLASS) return false;
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(p0);
    return managed::is_subclass(k, managed::classes.object);
}

}  // namespace

Registration::Registration(const char* n, void* f) : name(n), fn(f), next(g_registrations) {
    g_registrations = this;
}

void set_game_module(uintptr_t base, uintptr_t size) {
    g_game_base = base;
    g_game_size = size;
}

void set_phase(const std::string& phase) { g_phase = phase; }
const std::string& current_phase() { return g_phase; }

bool bind_all() {
    std::map<std::string, Registration*> by_name;
    for (Registration* r = g_registrations; r; r = r->next) {
        if (by_name.count(r->name)) RWARN("icalls", "implementation registered twice: %s", r->name);
        by_name[r->name] = r;
    }

    size_t count = 0;
    const Il2CppAssembly** assemblies = il2cpp::il2cpp_domain_get_assemblies(il2cpp::il2cpp_domain_get(), &count);
    int images = 0;
    for (size_t a = 0; a < count; a++) {
        const Il2CppImage* image = il2cpp::il2cpp_assembly_get_image(assemblies[a]);
        const char* image_name = il2cpp::il2cpp_image_get_name(image);
        if (!is_engine_image(image_name)) continue;
        images++;
        size_t classes = il2cpp::il2cpp_image_get_class_count(image);
        for (size_t c = 0; c < classes; c++) {
            Il2CppClass* klass = const_cast<Il2CppClass*>(il2cpp::il2cpp_image_get_class(image, c));
            if (!klass) continue;
            void* iter = nullptr;
            while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(klass, &iter)) {
                uint32_t iflags = 0;
                il2cpp::il2cpp_method_get_flags(m, &iflags);
                if (!(iflags & kMethodImplInternalCall)) continue;
                Icall ic;
                ic.name = managed::method_full_name(m);
                ic.image = image_name;
                const Il2CppType* ret = il2cpp::il2cpp_method_get_return_type(m);
                ic.return_type = managed::type_full_name(ret);
                ic.hidden_return_size = hidden_return_size(ret);
                ic.creates_placeholder = constructs_engine_object(m);
                void* target = nullptr;
                if (il2cpp::il2cpp_resolve_icall(ic.name.c_str())) {
                    ic.kind = Kind::Libil2cpp;
                } else {
                    auto it = by_name.find(ic.name);
                    if (it == by_name.end()) it = by_name.find(managed::method_short_name(m));
                    if (it != by_name.end()) {
                        ic.kind = Kind::Implemented;
                        target = it->second->fn;
                        it->second->used = true;
                    } else {
                        ic.kind = Kind::Stubbed;
                    }
                }
                size_t index = g_icalls.size();
                g_icalls.push_back(ic);
                g_targets.push_back(target);
                g_method_infos.push_back(m);
                if (ic.kind == Kind::Libil2cpp) continue;
                void* thunk = ic.kind == Kind::Implemented ? make_counting_thunk(index, target) : make_stub_thunk(index);
                il2cpp::il2cpp_add_internal_call(g_icalls[index].name.c_str(), reinterpret_cast<Il2CppMethodPointer>(thunk));
            }
        }
    }

    int impl = 0, stub = 0, lib = 0, hidden = 0, creators = 0;
    for (const Icall& ic : g_icalls) {
        if (ic.kind == Kind::Stubbed && ic.hidden_return_size) hidden++;
        if (ic.kind == Kind::Stubbed && ic.creates_placeholder) creators++;
        if (ic.kind == Kind::Implemented) impl++;
        else if (ic.kind == Kind::Stubbed) stub++;
        else lib++;
    }
    RLOG("icalls", "%zu engine icalls in %d UnityEngine* images: %d implemented, %d stubbed, %d already in libil2cpp",
         g_icalls.size(), images, impl, stub, lib);
    RLOG("icalls", "stubs returning a struct through a hidden pointer: %d; object-constructor stubs: %d", hidden, creators);
    for (Registration* r = g_registrations; r; r = r->next)
        if (!r->used) RWARN("icalls", "implementation matches no metadata method: %s", r->name);
    return !g_icalls.empty();
}

bool dump_names(const char* path) {
    std::vector<std::string> names;
    for (const Icall& ic : g_icalls) names.push_back(ic.name);
    std::sort(names.begin(), names.end());
    std::FILE* f = std::fopen(path, "wb");
    if (!f) {
        RERROR("icalls", "cannot write %s", path);
        return false;
    }
    for (const std::string& n : names) std::fprintf(f, "%s\n", n.c_str());
    std::fclose(f);
    RLOG("icalls", "wrote %zu icall names to %s", names.size(), path);
    return true;
}

const std::vector<Icall>& all() { return g_icalls; }
void* implementation(size_t index) { return index < g_targets.size() ? g_targets[index] : nullptr; }
std::vector<const MethodInfo*> methods() { return g_method_infos; }

std::vector<const Icall*> called_in_order() {
    std::vector<const Icall*> out;
    for (const Icall& ic : g_icalls)
        if (ic.first_order >= 0) out.push_back(&ic);
    std::sort(out.begin(), out.end(), [](const Icall* a, const Icall* b) { return a->first_order < b->first_order; });
    return out;
}

}  // namespace radical::icalls


extern "C" uint64_t radical_stub_called(uint64_t index, uint64_t rcx, uint64_t return_address) {
    radical::icalls::Icall& ic = radical::icalls::g_icalls[index];
    if (ic.calls++ == 0) radical::icalls::note_first_call(ic, return_address);
    radical::icalls::trace_stub(index);
    if (ic.creates_placeholder && rcx) {
        auto* self = reinterpret_cast<Il2CppObject*>(rcx);
        if (!radical::managed::cached_ptr(self)) {
            auto* native = new radical::Placeholder();
            radical::managed::bind_wrapper(native, self);
            native->name = "";
        }
        return ic.return_type == "System.Boolean" ? 1 : 0;
    }
    if (ic.hidden_return_size > 0 && rcx) {
        std::memset(reinterpret_cast<void*>(rcx), 0, ic.hidden_return_size);
        return rcx;
    }
    return 0;
}

extern "C" void radical_icall_entered(uint64_t index, uint64_t return_address, const void* regs) {
    radical::icalls::Icall& ic = radical::icalls::g_icalls[index];
    if (ic.calls++ == 0) radical::icalls::note_first_call(ic, return_address);
    radical::icalls::trace_call(index, regs);
}
