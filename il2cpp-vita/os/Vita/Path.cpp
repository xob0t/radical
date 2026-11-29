// Radical: os::Path for the PS Vita. The eboot is app0:/eboot.bin; paths start with a device ("ux0:", "app0:").
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/Path.h"

#include <string>

namespace il2cpp
{
namespace os
{
    std::string Path::GetExecutablePath()
    {
        return "app0:/eboot.bin";
    }

    std::string Path::GetApplicationFolder()
    {
        return "app0:";
    }

    std::string Path::GetTempPath()
    {
        return "ux0:data";
    }

    bool Path::IsAbsolute(const std::string& path)
    {
        if (path.empty())
            return false;
        if (path[0] == '/')
            return true;
        // A device prefix: letters and digits, then a colon ("ux0:", "app0:", "savedata0:").
        for (size_t i = 0; i < path.size(); ++i)
        {
            char c = path[i];
            if (c == ':')
                return i > 0;
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
                return false;
        }
        return false;
    }
}
}

#endif
