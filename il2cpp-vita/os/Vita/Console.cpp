// Radical: os::Console for the PS Vita. There is no terminal: no keys, no echo, no tty setup.
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/Console.h"

namespace il2cpp
{
namespace os
{
namespace Console
{
    int32_t InternalKeyAvailable(int32_t) { return 0; }
    bool SetBreak(bool) { return false; }
    bool SetEcho(bool) { return false; }
    bool TtySetup(const std::string&, const std::string&, uint8_t*, int32_t**) { return false; }
    const char* NewLine() { return "\n"; }
}
}
}

#endif
