// The console agent: a small safe app that answers what FTP can't on a PS Vita. tools/vita-console/device.py installs
// it, writes a request and launches it; the agent writes its answer and exits.
//
// Request, ux0:data/radical-console/request.txt (one command a line):
//   id <token>          echoed in the answer, so the host knows the answer is this request's
//   df <device>         the device's size and free space (ux0:, ur0:, ...)
//   hash <folder>       every file under the folder, recursively: its path relative to the folder, size and SHA-256
// Answer, ux0:data/radical-console/result.txt, written whole to result.txt.tmp and renamed at the end:
//   id <token>
//   df <device> max <bytes> free <bytes> via <call>    or  df <device> error 0x<code>
//   hash <folder> files <n> bytes <total> seconds <s>  or  hash <folder> error 0x<code> <path>
//   file <relative path>\t<size>\t<sha256>             one per file, after its hash line
//   dir <relative path>                                 one per folder below the one hashed
//   DONE <token>
// ux0:data/radical-console/progress.txt holds the bytes hashed so far, rewritten every 64 MiB, so the host can tell a
// long hash from a hung app.
// Every write is checked: a short write is continued, and a failed one (or the final rename) is reported. A failed
// progress write goes into the answer ("error progress ..."); when the answer itself can't be written, the agent
// writes ux0:data/radical-console/error.txt ("id <token>" and what failed), which device.py raises at once, and
// prints it to the system log.
//
// The agent is built safe (vita_create_self without UNSAFE), like Radical's other eboots: what a safe app can open is
// what Radical's apps open (docs/vita-il2cpp.md, "What a safe eboot can open"). It only reads, but for its own folder.
#include <psp2/appmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/dirent.h>
#include <psp2/io/devctl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "core/sha256.h"

namespace {

const char* const kDir = "ux0:data/radical-console";
const std::string kRequest = std::string(kDir) + "/request.txt";
const std::string kResult = std::string(kDir) + "/result.txt";
const std::string kProgress = std::string(kDir) + "/progress.txt";
const std::string kError = std::string(kDir) + "/error.txt";

std::string out;
std::string progress_error;  // the first failed progress write, reported in the answer
uint64_t hashed = 0, next_progress = 64ull << 20;
std::vector<uint8_t> buffer(1 << 20);

void appendf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void appendf(const char* fmt, ...) {
    char line[1200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    out += line;
}

// Writes the whole of data to path: short writes are continued. "" on success, else what failed.
std::string write_file(const std::string& path, const std::string& data) {
    char why[200];
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) {
        snprintf(why, sizeof why, "open %s: 0x%08X", path.c_str(), unsigned(fd));
        return why;
    }
    size_t done = 0;
    while (done < data.size()) {
        const int n = sceIoWrite(fd, data.data() + done, data.size() - done);
        if (n <= 0) {
            sceIoClose(fd);
            snprintf(why, sizeof why, "write %s at %zu of %zu bytes: 0x%08X", path.c_str(), done, data.size(),
                     unsigned(n));
            return why;
        }
        done += size_t(n);
    }
    const int r = sceIoClose(fd);
    if (r < 0) {
        snprintf(why, sizeof why, "close %s: 0x%08X", path.c_str(), unsigned(r));
        return why;
    }
    return "";
}

void progress() {
    sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
    if (hashed < next_progress) return;
    next_progress = hashed + (64ull << 20);
    char line[40];
    snprintf(line, sizeof line, "%llu\n", (unsigned long long)hashed);
    const std::string err = write_file(kProgress, line);
    if (!err.empty() && progress_error.empty()) progress_error = err;
}

// SceIoDevInfo, as sceIoDevctl 0x3001 fills it.
struct DevInfo {
    SceOff max_size;
    SceOff free_size;
    SceSize cluster_size;
    void* unk;
};

void df(const std::string& dev) {
    DevInfo info = {};
    int r = sceIoDevctl(dev.c_str(), 0x3001, nullptr, 0, &info, sizeof info);
    if (r >= 0) {
        appendf("df %s max %llu free %llu via sceIoDevctl\n", dev.c_str(), (unsigned long long)info.max_size,
                (unsigned long long)info.free_size);
        return;
    }
    uint64_t max = 0, free = 0;
    int r2 = sceAppMgrGetDevInfo(dev.c_str(), &max, &free);
    if (r2 >= 0) {
        appendf("df %s max %llu free %llu via sceAppMgrGetDevInfo\n", dev.c_str(), (unsigned long long)max,
                (unsigned long long)free);
        return;
    }
    appendf("df %s error 0x%08X 0x%08X\n", dev.c_str(), unsigned(r), unsigned(r2));
}

struct Walk {
    std::string files, dirs;
    unsigned count = 0;
    uint64_t bytes = 0;
    int error = 0;
    std::string error_path;
};

bool hash_file(const std::string& path, uint64_t size, char hex_out[65], Walk& w) {
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) {
        w.error = fd;
        w.error_path = path;
        return false;
    }
    radical::Sha256 h;
    uint64_t total = 0;
    for (;;) {
        int n = sceIoRead(fd, buffer.data(), buffer.size());
        if (n < 0) {
            sceIoClose(fd);
            w.error = n;
            w.error_path = path;
            return false;
        }
        if (n == 0) break;
        h.update(buffer.data(), size_t(n));
        total += unsigned(n);
        hashed += unsigned(n);
        progress();
    }
    sceIoClose(fd);
    uint8_t d[32];
    h.finish(d);
    std::string x = radical::hex(d, 32);
    std::memcpy(hex_out, x.c_str(), 65);
    if (total != size) {
        w.error = -1;
        w.error_path = path + " (read " + std::to_string(total) + " of " + std::to_string(size) + " bytes)";
        return false;
    }
    return true;
}

void walk(const std::string& root, const std::string& rel, Walk& w) {
    const std::string dir = rel.empty() ? root : root + "/" + rel;
    SceUID d = sceIoDopen(dir.c_str());
    if (d < 0) {
        w.error = d;
        w.error_path = dir;
        return;
    }
    std::vector<std::pair<std::string, SceIoStat>> entries;
    SceIoDirent e;
    for (;;) {
        std::memset(&e, 0, sizeof e);
        int r = sceIoDread(d, &e);
        if (r < 0) {
            w.error = r;
            w.error_path = dir;
            break;
        }
        if (r == 0) break;
        if (!std::strcmp(e.d_name, ".") || !std::strcmp(e.d_name, "..")) continue;
        entries.emplace_back(e.d_name, e.d_stat);
    }
    sceIoDclose(d);
    for (auto& [name, st] : entries) {
        if (w.error) return;
        const std::string sub = rel.empty() ? name : rel + "/" + name;
        if (SCE_S_ISDIR(st.st_mode)) {
            w.dirs += "dir " + sub + "\n";
            walk(root, sub, w);
            continue;
        }
        char hex[65];
        const uint64_t size = uint64_t(st.st_size);
        if (!hash_file(root + "/" + sub, size, hex, w)) return;
        char line[64];
        snprintf(line, sizeof line, "\t%llu\t", (unsigned long long)size);
        w.files += "file " + sub + line + hex + "\n";
        w.count++;
        w.bytes += size;
    }
}

void hash(const std::string& folder) {
    Walk w;
    const SceInt64 t0 = sceKernelGetProcessTimeWide();
    walk(folder, "", w);
    const double s = double(sceKernelGetProcessTimeWide() - t0) / 1e6;
    if (w.error) {
        appendf("hash %s error 0x%08X %s\n", folder.c_str(), unsigned(w.error), w.error_path.c_str());
        return;
    }
    appendf("hash %s files %u bytes %llu seconds %.1f\n", folder.c_str(), w.count, (unsigned long long)w.bytes, s);
    out += w.files;
    out += w.dirs;
}

std::string read_request() {
    SceUID fd = sceIoOpen(kRequest.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return "";
    std::string s;
    char buf[4096];
    int n;
    while ((n = sceIoRead(fd, buf, sizeof buf)) > 0) s.append(buf, size_t(n));
    sceIoClose(fd);
    return s;
}

// The answer couldn't be written: error.txt says why (the host raises it), and so does the system log.
void report_failure(const std::string& token, const std::string& what) {
    sceClibPrintf("radical console agent: %s\n", what.c_str());
    const std::string err = write_file(kError, "id " + token + "\n" + what + "\n");
    if (!err.empty()) sceClibPrintf("radical console agent: and error.txt: %s\n", err.c_str());
}

}  // namespace

int main() {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(kDir, 0777);
    sceIoRemove(kResult.c_str());
    sceIoRemove(kProgress.c_str());
    sceIoRemove(kError.c_str());
    const std::string req = read_request();
    std::string token = "-";
    size_t pos = 0;
    while (pos < req.size()) {
        size_t end = req.find('\n', pos);
        if (end == std::string::npos) end = req.size();
        std::string line = req.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const size_t sp = line.find(' ');
        if (sp == std::string::npos) continue;
        const std::string cmd = line.substr(0, sp), arg = line.substr(sp + 1);
        if (cmd == "id") {
            token = arg;
            appendf("id %s\n", arg.c_str());
        } else if (cmd == "df") {
            df(arg);
        } else if (cmd == "hash") {
            hash(arg);
        } else {
            appendf("unknown %s\n", cmd.c_str());
        }
    }
    if (!progress_error.empty()) appendf("error progress %s\n", progress_error.c_str());
    appendf("DONE %s\n", token.c_str());
    const std::string tmp = kResult + ".tmp";
    std::string err = write_file(tmp, out);
    if (err.empty()) {
        sceIoRemove(kResult.c_str());
        const int r = sceIoRename(tmp.c_str(), kResult.c_str());
        if (r < 0) {
            char why[200];
            snprintf(why, sizeof why, "rename %s to %s: 0x%08X", tmp.c_str(), kResult.c_str(), unsigned(r));
            err = why;
        }
    }
    if (!err.empty()) {
        report_failure(token, err);
        sceKernelExitProcess(1);
        return 1;
    }
    sceKernelExitProcess(0);
    return 0;
}
