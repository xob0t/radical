# Generate platform adaptations only in this build. Never edit shared or user-supplied sources.
function(px_adapt lib rel)
  file(READ "${physx_sdk_SOURCE_DIR}/${rel}" code)
  set(i 2)
  while(i LESS ARGC)
    math(EXPR next "${i}+1")
    string(REPLACE "${ARGV${i}}" "${ARGV${next}}" result "${code}")
    if(result STREQUAL code)
      message(FATAL_ERROR "PhysX: missing pattern '${ARGV${i}}' in ${rel}")
    endif()
    set(code "${result}")
    math(EXPR i "${i}+2")
  endwhile()
  set(out "${CMAKE_CURRENT_BINARY_DIR}/${rel}")
  file(CONFIGURE OUTPUT "${out}" CONTENT "@code@" @ONLY)
  if(lib)
    get_target_property(src ${lib} SOURCES)
    list(REMOVE_ITEM src "${physx_sdk_SOURCE_DIR}/${rel}")
    set_property(TARGET ${lib} PROPERTY SOURCES "${src};${out}")
  endif()
endfunction()

include_directories(BEFORE "${CMAKE_CURRENT_BINARY_DIR}/pxshared/include")
if(MINGW)
  # Use upstream's GCC SSE2 implementation. MSVC exposes __m128 lanes as named fields.
  set(foundation physx/source/foundation/include)
  file(COPY "${physx_sdk_SOURCE_DIR}/${foundation}/" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/${foundation}"
       PATTERN "PsAoS.h" EXCLUDE PATTERN "PsInlineAoS.h" EXCLUDE PATTERN "PsUnixSse2AoS.h" EXCLUDE
       PATTERN "PsUnixTrigConstants.h" EXCLUDE PATTERN "PsWindowsInclude.h" EXCLUDE)
  px_adapt("" ${foundation}/unix/sse2/PsUnixSse2AoS.h "#if PX_EMSCRIPTEN" "#if PX_EMSCRIPTEN || defined(__MINGW32__)")
  # COFF needs selectany for the shared vector constants. GCC's ELF weak aliases collide at link time.
  px_adapt("" ${foundation}/unix/PsUnixTrigConstants.h "#if PX_UWP" "#if PX_UWP || defined(__MINGW32__)")
  px_adapt("" ${foundation}/windows/PsWindowsInclude.h
    "#define _WIN32_WINNT 0x0501" "#ifndef _WIN32_WINNT\n#define _WIN32_WINNT 0x0501\n#endif"
    "#define NOMINMAX" "#ifndef NOMINMAX\n#define NOMINMAX\n#endif")
  include_directories(BEFORE "${CMAKE_CURRENT_BINARY_DIR}/${foundation}")
  foreach(header PsAoS PsInlineAoS)
    px_adapt("" ${foundation}/${header}.h "#if PX_WINDOWS" "#if 0" "#elif(PX_UNIX_FAMILY" "#elif(PX_GCC_FAMILY || PX_UNIX_FAMILY")
  endforeach()
  px_adapt("" pxshared/include/foundation/PxPreprocessor.h
    "#if PX_MICROSOFT_FAMILY\n#define PX_ALIGN" "#if PX_VC\n#define PX_ALIGN"
    "#if PX_MICROSOFT_FAMILY\n#define PX_NOALIAS" "#if PX_VC\n#define PX_NOALIAS"
    "#elif PX_LINUX // Workaround" "#elif PX_LINUX || PX_GCC // Workaround")
  px_adapt(PhysXFoundation physx/source/foundation/src/windows/PsWindowsThread.cpp
    "__try" "#if PX_VC\n\t\t__try"
    "// this runs if not attached to a debugger (thus not really naming the thread)\n\t\t}"
    "\n\t\t}\n#endif")
elseif(VITA OR RADICAL_SWITCH)
  # Use the Unix implementation with newlib and the console SDK's pthreads. There are no worker
  # threads, Linux affinity syscalls, priority inheritance or GNU FP trap controls.
  px_adapt("" pxshared/include/foundation/PxPreprocessor.h
    "#elif defined(__linux__)" "#elif defined(__arm__) || defined(__SWITCH__) || defined(__linux__)")
  # Enable ARM NEON SIMD (COMPILE_VECTOR_INTRINSICS=1): Vita maps __arm__ to PX_LINUX,
  # whereas upstream PsVecMath.h only enables NEON for PX_ANDROID/PX_IOS/PX_UWP/PX_SWITCH.
  set(foundation physx/source/foundation/include)
  file(COPY "${physx_sdk_SOURCE_DIR}/${foundation}/" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/${foundation}"
       PATTERN "PsVecMath.h" EXCLUDE PATTERN "PsUnixNeonInlineAoS.h" EXCLUDE)
  px_adapt("" ${foundation}/PsVecMath.h
    "#elif PX_ANDROID && PX_NEON" "#elif (PX_ANDROID || PX_LINUX) && PX_NEON")
  # Avoid out-of-range lane immediates (e.g. V4SplatElement<2> passing index=2 into a 2-lane
  # vdupq_lane_*) in dead branches under ARMv7 GCC.
  px_adapt("" ${foundation}/unix/neon/PsUnixNeonInlineAoS.h
    "\tif(index < 2)\n\t{\n\t\treturn vdupq_lane_u32(vget_low_u32(a), index);\n\t}"
    "\tif(index == 0)\n\t{\n\t\treturn vdupq_lane_u32(vget_low_u32(a), 0);\n\t}\n\telse if(index == 1)\n\t{\n\t\treturn vdupq_lane_u32(vget_low_u32(a), 1);\n\t}"
    "\tif(index < 2)\n\t{\n\t\treturn vdupq_lane_f32(vget_low_f32(a), index);\n\t}"
    "\tif(index == 0)\n\t{\n\t\treturn vdupq_lane_f32(vget_low_f32(a), 0);\n\t}\n\telse if(index == 1)\n\t{\n\t\treturn vdupq_lane_f32(vget_low_f32(a), 1);\n\t}")
  include_directories(BEFORE "${CMAKE_CURRENT_BINARY_DIR}/${foundation}")
  set(unix physx/source/foundation/src/unix)
  px_adapt(PhysXFoundation ${unix}/PsUnixFPU.cpp
    "fedisableexcept(FE_ALL_EXCEPT);" ""
    "feenableexcept(FE_INVALID | FE_DIVBYZERO | FE_OVERFLOW);" "")
  if(VITA)
    # Keep the SDK's recursive lock contract and opaque, getSize()-allocated
    # storage. Vita's pthread mutex pays for a kernel semaphore per lock.
    # The engine's wait queue only needs a semaphore per contending thread.
    target_include_directories(PhysXFoundation PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
    px_adapt(PhysXFoundation ${unix}/PsUnixMutex.cpp
      "#include <pthread.h>" "#include \"core/mutex.h\""
      "pthread_mutex_t lock;" "::radical::platform::RecursiveMutex lock;"
      "pthread_mutexattr_t attr;" "#if 0"
      "pthread_mutexattr_destroy(&attr);" "#endif\n\t::new (getMutex(this)) MutexUnixImpl{};"
      "pthread_mutex_destroy(&getMutex(this)->lock);" "getMutex(this)->~MutexUnixImpl();"
      "int err = pthread_mutex_lock(&getMutex(this)->lock);" "getMutex(this)->lock.lock();"
      "int err = pthread_mutex_unlock(&getMutex(this)->lock);" "getMutex(this)->lock.unlock();"
      "PX_ASSERT(!err);" ""
      "PX_UNUSED(err);" ""
      "!pthread_mutex_trylock(&getMutex(this)->lock)" "getMutex(this)->lock.try_lock()")
  else()
    px_adapt(PhysXFoundation ${unix}/PsUnixMutex.cpp
      "pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);" "")
  endif()
  if(RADICAL_SWITCH)
    set(thread_header "switch.h")
    set(thread_yield "svcSleepThread(0)")
    set(thread_id "int(threadGetCurHandle())")
  else()
    set(thread_header "psp2/kernel/threadmgr.h")
    set(thread_yield "sceKernelDelayThread(1)")
    set(thread_id "int(uintptr_t(pthread_self()))")
  endif()
  # Adapt PsUnixThread.cpp for newlib: no <bits/local_lim.h> or Linux syscalls, and Vita's
  # sched_yield() does not yield equal-priority FIFO threads on Core 2 (use sceKernelDelayThread(1)
  # like radical::platform::yield_thread() so PhysX WAIT_FOR_PROGRESS loops cannot livelock).
  px_adapt(PhysXFoundation ${unix}/PsUnixThread.cpp
    "#include <bits/local_lim.h>" ""
    "#include <unistd.h>" "#include <unistd.h>\n#include <${thread_header}>"
    "#if !PX_PS4\n#include <sys/syscall.h>" "#if 0"
    "syscall(__NR_gettid)" "${thread_id}"
    "sched_yield();" "${thread_yield};"
    "#elif !PX_APPLE_FAMILY // Apple" "#elif 0 // Apple"
    "#if !PX_APPLE_FAMILY" "#if !PX_APPLE_FAMILY && !defined(__SWITCH__)")
endif()
