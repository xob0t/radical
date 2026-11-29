// Radical: os::Image for the PS Vita. There is no managed-code section (IL2CPP_PLATFORM_SUPPORTS_CUSTOM_SECTIONS 0),
// so Initialize has nothing to find; the image base is where the kernel loaded the eboot's first segment.
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/Image.h"

#include <psp2/kernel/modulemgr.h>
#include <string.h>

namespace il2cpp
{
namespace os
{
namespace Image
{
    static void* s_ImageBase;

    void Initialize()
    {
        SceKernelModuleInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        SceUID modules[1];
        SceSize count = 1;
        // The first module of the list for this process is the eboot itself.
        if (sceKernelGetModuleList(0xFF, modules, &count) >= 0 && count > 0 &&
            sceKernelGetModuleInfo(modules[0], &info) >= 0)
            s_ImageBase = info.segments[0].vaddr;
    }

    void* GetImageBase()
    {
        return s_ImageBase;
    }
}
}
}

#endif
