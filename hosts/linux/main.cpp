// Native Linux x86-64 host for Radical (OS glue over hosts/common/host_common.cpp; see docs/linux.md).
#include <dlfcn.h>
#include <dirent.h>
#include <limits.h>
#include <link.h>
#include <signal.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "common/host_common.h"
#include "core/log.h"
#include "player/timing.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"

using namespace radical;

namespace {

bool linux_exists(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0;
}

bool linux_is_dir(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Resolves `p` against the current working directory without requiring the target to exist yet.
bool linux_full_path(const std::string& p, std::string& out, std::string& err) {
    if (p.empty()) {
        err = "empty path";
        return false;
    }
    std::string combined;
    if (p[0] == '/') {
        combined = p;
    } else {
        char cwd[PATH_MAX];
        if (!::getcwd(cwd, sizeof cwd)) {
            err = std::strerror(errno);
            return false;
        }
        combined = std::string(cwd) + "/" + p;
    }
    // Lexically normalize '.' and '..' components so non-existent output paths work cleanly.
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < combined.size()) {
        while (i < combined.size() && combined[i] == '/') i++;
        size_t j = i;
        while (j < combined.size() && combined[j] != '/') j++;
        if (j > i) {
            std::string seg = combined.substr(i, j - i);
            if (seg == ".") {
                // skip
            } else if (seg == "..") {
                if (!parts.empty()) parts.pop_back();
            } else {
                parts.push_back(std::move(seg));
            }
        }
        i = j;
    }
    std::string res = "/";
    for (size_t k = 0; k < parts.size(); k++) {
        if (k > 0) res += '/';
        res += parts[k];
    }
    out = std::move(res);
    return true;
}

void linux_make_dirs(const std::string& p) {
    for (size_t i = 1; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/') ::mkdir(p.substr(0, i).c_str(), 0755);
    }
}

bool linux_chdir_to(const std::string& path, std::string& err) {
    if (::chdir(path.c_str()) == 0) return true;
    err = std::strerror(errno);
    return false;
}

std::FILE* linux_fopen_rb(const std::string& path) { return std::fopen(path.c_str(), "rb"); }
std::FILE* linux_fopen_wb(const std::string& path) { return std::fopen(path.c_str(), "wb"); }

bool linux_remove_file_if_exists(const std::string& path, std::string& err) {
    if (::unlink(path.c_str()) == 0 || errno == ENOENT) return true;
    err = std::strerror(errno);
    return false;
}

host::Platform make_platform();

std::string linux_sha256_file(const std::string& path) { return host::sha256_file_software(path, make_platform()); }

std::string linux_exe_dir() {
    char buf[PATH_MAX];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return ".";
    buf[n] = '\0';
    const std::string s(buf);
    const size_t slash = s.find_last_of('/');
    return slash == std::string::npos ? "." : s.substr(0, slash);
}

bool linux_get_env(const char* name, std::string& out) {
    const char* v = std::getenv(name);
    if (!v) return false;
    out = v;
    return true;
}

bool linux_set_env(const char* name, const std::string& value, std::string& err) {
    if (::setenv(name, value.c_str(), 1) == 0) return true;
    err = std::strerror(errno);
    return false;
}

bool linux_find_data_dir(const std::string& game_dir, std::string& data_dir, std::string& exe_path) {
    DIR* d = ::opendir(game_dir.c_str());
    if (!d) return false;
    bool found = false;
    while (struct dirent* ent = ::readdir(d)) {
        const std::string name = ent->d_name;
        if (name.size() > 5 && name.compare(name.size() - 5, 5, "_Data") == 0 && linux_is_dir(game_dir + "/" + name)) {
            data_dir = game_dir + "/" + name;
            exe_path = game_dir + "/" + name.substr(0, name.size() - 5);
            found = true;
            break;
        }
    }
    ::closedir(d);
    return found;
}

std::vector<std::string> linux_list_plugins(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return out;
    while (struct dirent* ent = ::readdir(d)) {
        const std::string name = ent->d_name;
        if (name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0 && !linux_is_dir(dir + "/" + name)) {
            out.push_back(name);
        }
    }
    ::closedir(d);
    return out;
}

std::string linux_to_unity_path(std::string path) { return path; }

// --- GameAssembly and plugins -----------------------------------------------------------------

void* g_game_assembly = nullptr;
std::atomic<uintptr_t> g_game_base{0};
std::atomic<uintptr_t> g_game_size{0};
std::atomic<uintptr_t> g_exe_base{0};
std::atomic<uintptr_t> g_exe_size{0};
std::string g_plugins_dir;
host::PluginPathCache<std::string> g_plugin_paths;  // stable storage: libil2cpp keeps the pointers we return
std::vector<uint8_t> g_alt_stack;
std::atomic<bool> g_in_crash{false};

void* resolve_export(const char* name, void*) { return ::dlsym(g_game_assembly, name); }

void linux_set_plugins_dir(const std::string& dir) { g_plugins_dir = dir; }

const Il2CppNativeChar* find_plugin(const Il2CppNativeChar* name) {
    if (!name || !*name) return name;
    const std::string n = name;
    if (n.find('/') == std::string::npos && n.find('\\') == std::string::npos) {
        for (const std::string& candidate : {g_plugins_dir + "/" + n, g_plugins_dir + "/" + n + ".so",
                                             g_plugins_dir + "/lib" + n + ".so"}) {
            if (linux_exists(candidate)) {
                const char* stored = g_plugin_paths.intern(candidate);
                RLOG("plugin", "P/Invoke library '%s' -> %s", n.c_str(), candidate.c_str());
                return stored;
            }
        }
    }
    RLOG("plugin", "P/Invoke library '%s' (not in Plugins, left to the system search)", n.c_str());
    return name;
}

struct ModuleRange {
    uintptr_t target = 0;
    uintptr_t base = 0;
    uintptr_t size = 0;
    bool found = false;
};

int find_module_range_cb(struct dl_phdr_info* info, size_t, void* data) {
    auto* out = static_cast<ModuleRange*>(data);
    uintptr_t min_start = UINTPTR_MAX;
    uintptr_t max_end = 0;
    bool contains_target = false;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        const uintptr_t seg_start = uintptr_t(info->dlpi_addr) + uintptr_t(ph.p_vaddr);
        const uintptr_t seg_end = seg_start + uintptr_t(ph.p_memsz);
        if (seg_start < min_start) min_start = seg_start;
        if (seg_end > max_end) max_end = seg_end;
        if (out->target >= seg_start && out->target < seg_end) contains_target = true;
    }
    if (contains_target && max_end > min_start) {
        out->base = min_start;
        out->size = max_end - min_start;
        out->found = true;
        return 1;
    }
    return 0;
}

bool linux_load_game_assembly(const std::string& ga_path) {
    g_game_assembly = ::dlopen(ga_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!g_game_assembly) {
        RERROR("host", "dlopen %s failed: %s", ga_path.c_str(), ::dlerror());
        return false;
    }
    if (void* sym = ::dlsym(g_game_assembly, "il2cpp_init")) {
        ModuleRange range{};
        range.target = reinterpret_cast<uintptr_t>(sym);
        ::dl_iterate_phdr(find_module_range_cb, &range);
        if (range.found) {
            g_game_base.store(range.base, std::memory_order_relaxed);
            g_game_size.store(range.size, std::memory_order_release);
            icalls::set_game_module(range.base, range.size);
            RLOG("host", "GameAssembly.so at 0x%llx, %llu bytes", (unsigned long long)range.base,
                 (unsigned long long)range.size);
        }
    }
    RLOG("host", "loaded %s", ga_path.c_str());
    player::timing::init();
    return il2cpp::load(resolve_export, nullptr);
}

// Async-signal-safe bounded stack formatter: never allocates, never calls stdio/snprintf/dladdr/backtrace.
struct SigBuf {
    char data[512];
    size_t len = 0;

    void append_char(char c) {
        if (len < sizeof data) data[len++] = c;
    }
    void append_str(const char* s) {
        if (!s) return;
        while (*s && len < sizeof data) data[len++] = *s++;
    }
    void append_dec(int v) {
        unsigned int u = 0;
        if (v < 0) {
            append_char('-');
            u = 0u - static_cast<unsigned int>(v);
        } else {
            u = static_cast<unsigned int>(v);
        }
        char tmp[16];
        size_t n = 0;
        do {
            tmp[n++] = char('0' + (u % 10u));
            u /= 10u;
        } while (u != 0 && n < sizeof tmp);
        while (n > 0) append_char(tmp[--n]);
    }
    void append_hex(uintptr_t v) {
        append_str("0x");
        char tmp[2 * sizeof(uintptr_t)];
        size_t n = 0;
        static constexpr char kHex[] = "0123456789abcdef";
        do {
            tmp[n++] = kHex[v & 0xfu];
            v >>= 4;
        } while (v != 0 && n < sizeof tmp);
        while (n > 0) append_char(tmp[--n]);
    }
    void append_addr(uintptr_t a) {
        const uintptr_t game_size = g_game_size.load(std::memory_order_acquire);
        if (game_size) {
            const uintptr_t game_base = g_game_base.load(std::memory_order_relaxed);
            if (a >= game_base && a < game_base + game_size) {
                append_str("GameAssembly+");
                append_hex(a - game_base);
                return;
            }
        }
        const uintptr_t exe_size = g_exe_size.load(std::memory_order_acquire);
        if (exe_size) {
            const uintptr_t exe_base = g_exe_base.load(std::memory_order_relaxed);
            if (a >= exe_base && a < exe_base + exe_size) {
                append_str("radical+");
                append_hex(a - exe_base);
                return;
            }
        }
        append_hex(a);
    }
};

void write_all_sig(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, data + off, len - off);
        if (n > 0) {
            off += size_t(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

uintptr_t crash_pc_from_ucontext(const void* uctx) {
    if (!uctx) return 0;
    const auto* uc = static_cast<const ucontext_t*>(uctx);
#if defined(__x86_64__)
    return static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
#elif defined(__aarch64__)
    return static_cast<uintptr_t>(uc->uc_mcontext.pc);
#elif defined(__i386__)
    return static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_EIP]);
#elif defined(__arm__)
    return static_cast<uintptr_t>(uc->uc_mcontext.arm_pc);
#else
    (void)uc;
    return 0;
#endif
}

void on_crash_signal(int sig, siginfo_t* info, void* uctx) {
    if (g_in_crash.exchange(true)) ::_exit(3);
    char phase[256];
    icalls::current_phase_copy(phase, sizeof phase);
    const uintptr_t pc = crash_pc_from_ucontext(uctx);
    SigBuf buf;
    buf.append_str("E native   signal ");
    buf.append_dec(sig);
    if (pc) {
        buf.append_str(" at ");
        buf.append_addr(pc);
    }
    if (info && (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE)) {
        buf.append_str(" (addr ");
        buf.append_hex(reinterpret_cast<uintptr_t>(info->si_addr));
        buf.append_char(')');
    }
    buf.append_str(" [");
    buf.append_str(phase);
    buf.append_str("]\n");
    write_all_sig(STDERR_FILENO, buf.data, buf.len);
    ::_exit(3);
}

void linux_install_crash_handlers() {
    // Pre-record the executable range outside signal context so on_crash_signal never calls dladdr().
    ModuleRange exe_range{};
    exe_range.target = reinterpret_cast<uintptr_t>(&linux_install_crash_handlers);
    ::dl_iterate_phdr(find_module_range_cb, &exe_range);
    if (exe_range.found) {
        g_exe_base.store(exe_range.base, std::memory_order_relaxed);
        g_exe_size.store(exe_range.size, std::memory_order_release);
    }

    // Give crash signals their own alternate stack so stack overflow can still be reported.
    const long sys_stksz = ::sysconf(_SC_SIGSTKSZ);
    const size_t alt_size = std::max<size_t>(64 * 1024, sys_stksz > 0 ? size_t(sys_stksz) : 0);
    g_alt_stack.resize(alt_size);
    stack_t ss{};
    ss.ss_sp = g_alt_stack.data();
    ss.ss_size = g_alt_stack.size();
    ss.ss_flags = 0;
    ::sigaltstack(&ss, nullptr);

    struct sigaction sa {};
    sa.sa_sigaction = on_crash_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_ONSTACK | SA_SIGINFO;
    ::sigaction(SIGSEGV, &sa, nullptr);
    ::sigaction(SIGILL, &sa, nullptr);
    ::sigaction(SIGBUS, &sa, nullptr);
    ::sigaction(SIGFPE, &sa, nullptr);
    ::sigaction(SIGABRT, &sa, nullptr);
}

[[noreturn]] void linux_fast_exit(int rc) {
    // Flush stdout only: fflush(nullptr) locks stderr and can deadlock if the log console thread is blocked on a pipe.
    std::fflush(stdout);
    ::_exit(rc);
}

host::Platform make_platform() {
    host::Platform p;
    p.path_sep = '/';
    p.default_game_assembly = "GameAssembly.so";
    p.full_path = &linux_full_path;
    p.exists = &linux_exists;
    p.is_dir = &linux_is_dir;
    p.make_dirs = &linux_make_dirs;
    p.chdir_to = &linux_chdir_to;
    p.fopen_rb = &linux_fopen_rb;
    p.fopen_wb = &linux_fopen_wb;
    p.remove_file_if_exists = &linux_remove_file_if_exists;
    p.sha256_file = &linux_sha256_file;
    p.exe_dir = &linux_exe_dir;
    p.get_env = &linux_get_env;
    p.set_env = &linux_set_env;
    p.find_data_dir = &linux_find_data_dir;
    p.list_plugins = &linux_list_plugins;
    p.to_unity_path = &linux_to_unity_path;
    p.install_crash_handlers = &linux_install_crash_handlers;
    p.set_plugins_dir = &linux_set_plugins_dir;
    p.find_plugin_callback = &find_plugin;
    p.load_game_assembly = &linux_load_game_assembly;
    p.fast_exit = &linux_fast_exit;
    return p;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(argc > 1 ? size_t(argc - 1) : 0);
    for (int i = 1; i < argc; i++) args.emplace_back(argv[i]);
    return host::run(args, make_platform());
}
