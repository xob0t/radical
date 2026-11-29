// Radical: native stack walking for libil2cpp on the PS Vita. newlib has no execinfo backtrace(), so frames come
// from libgcc's ARM EHABI unwinder (_Unwind_Backtrace) over the unwind tables GCC emits with -fexceptions.
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/StackTrace.h"

#include <stdint.h>
#include <stdio.h>

// vitasdk's GCC ships libgcc's ARM EHABI unwinder without its unwind.h; these are the declarations we use.
extern "C" {
typedef int _Unwind_Reason_Code;  // _URC_*: 0 = _URC_NO_REASON, 5 = _URC_END_OF_STACK
struct _Unwind_Context;
typedef _Unwind_Reason_Code (*_Unwind_Trace_Fn)(struct _Unwind_Context*, void*);
_Unwind_Reason_Code _Unwind_Backtrace(_Unwind_Trace_Fn, void*);
int _Unwind_VRS_Get(struct _Unwind_Context*, int regclass, uint32_t regno, int representation, void* valuep);
}
static const _Unwind_Reason_Code _URC_NO_REASON = 0;
static const _Unwind_Reason_Code _URC_END_OF_STACK = 5;

static uintptr_t _Unwind_GetIP(struct _Unwind_Context* context)
{
    uint32_t pc = 0;
    _Unwind_VRS_Get(context, 0 /* _UVRSC_CORE */, 15 /* pc */, 0 /* _UVRSD_UINT32 */, &pc);
    return pc & ~(uint32_t)1;  // drop the Thumb bit
}

namespace il2cpp
{
namespace os
{
    namespace
    {
        const int kMaxFrames = 128;

        struct Frames
        {
            Il2CppMethodPointer pcs[kMaxFrames];
            int count;
        };

        _Unwind_Reason_Code Collect(struct _Unwind_Context* context, void* arg)
        {
            Frames* frames = static_cast<Frames*>(arg);
            uintptr_t pc = _Unwind_GetIP(context);
            if (pc == 0)
                return _URC_END_OF_STACK;
            if (frames->count >= kMaxFrames)
                return _URC_END_OF_STACK;
            frames->pcs[frames->count++] = reinterpret_cast<Il2CppMethodPointer>(pc);
            return _URC_NO_REASON;
        }

        void Capture(Frames& frames)
        {
            frames.count = 0;
            _Unwind_Backtrace(Collect, &frames);
        }
    }

    void StackTrace::WalkStackNative(WalkStackCallback callback, void* context, WalkOrder walkOrder)
    {
        Frames frames;
        Capture(frames);
        for (int i = 0; i < frames.count; ++i)
        {
            int index = walkOrder == kFirstCalledToLastCalled ? frames.count - 1 - i : i;
            if (!callback(frames.pcs[index], context))
                break;
        }
    }

    std::string StackTrace::NativeStackTrace()
    {
        Frames frames;
        Capture(frames);
        std::string out;
        char line[32];
        for (int i = 0; i < frames.count; ++i)
        {
            snprintf(line, sizeof(line), "#%02d %p\n", i, reinterpret_cast<void*>(frames.pcs[i]));
            out += line;
        }
        return out;
    }

    const void* StackTrace::GetStackPointer()
    {
        return __builtin_frame_address(0);
    }
}
}

#endif
