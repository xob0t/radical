// Tests of il2cpp-vita/os/Vita/DevicePath.h: the path the Vita's file calls are given once a device path the class
// libraries joined onto the current directory gets its own device back. Built on PC (radical_device_path_test); run
// with `ctest --test-dir build` or directly. Exit 0 when every check passes.
#include <cstdio>
#include <cstring>

#include "DevicePath.h"

namespace {

int failures = 0;

void check(const char* in, const char* want) {
    const char* got = radical_vita::device_path(in);
    if (std::strcmp(got, want) == 0) return;
    std::printf("FAIL device_path(\"%s\"): \"%s\", want \"%s\"\n", in, got, want);
    failures++;
}

}  // namespace

int main() {
    // What Path.GetFullPath makes of a device path (persistentDataPath and the game's own names), and what is meant.
    check("app0:/ux0:data/radical/T2D/Terminator_SaveSettings.dat", "ux0:data/radical/T2D/Terminator_SaveSettings.dat");
    check("app0:/ux0:data/radical/Terminator 2D_ NO FATE/x.dat", "ux0:data/radical/Terminator 2D_ NO FATE/x.dat");
    check("app0:/ux0:radical-data/t2d/Data/StreamingAssets/a", "ux0:radical-data/t2d/Data/StreamingAssets/a");
    check("app0:/app0:/il2cpp_data/Metadata/global-metadata.dat", "app0:/il2cpp_data/Metadata/global-metadata.dat");
    check("app0://savedata0:/a", "savedata0:/a");
    check("/ux0:data/x", "ux0:data/x");
    check("ux0:data/app0:/x", "app0:/x");  // the last device wins, as the last "/" root does in POSIX
    // Paths with one device, or none, are unchanged.
    check("ux0:data/radical/x", "ux0:data/radical/x");
    check("app0:/eboot.bin", "app0:/eboot.bin");
    check("app0:", "app0:");
    check("ux0:", "ux0:");
    check("relative/file.txt", "relative/file.txt");
    check("", "");
    // A colon that isn't after a device name is part of a file name.
    check("ux0:data/a:b", "ux0:data/a:b");
    check("ux0:data/Save:1/x", "ux0:data/Save:1/x");
    check("ux0:data/1ux0:y", "ux0:data/1ux0:y");
    check("ux0:data/ux:y", "ux0:data/ux:y");
    if (radical_vita::device_path(nullptr) != nullptr) {
        std::printf("FAIL device_path(nullptr) isn't null\n");
        failures++;
    }
    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("device_path: all checks passed\n");
    return 0;
}
