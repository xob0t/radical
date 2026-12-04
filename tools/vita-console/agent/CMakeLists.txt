# The console agent (agent.cpp): built by tools/vita-console/build.sh on the Vita host, in vitasdk/vitasdk. Safe, like every
# Radical eboot.
cmake_minimum_required(VERSION 3.20)
set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "")
project(radical_console_agent CXX)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
set(CMAKE_CXX_STANDARD 17)

add_executable(radical_console_agent agent.cpp ../../../runtime/core/sha256.cpp)
target_include_directories(radical_console_agent PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../runtime)
target_compile_options(radical_console_agent PRIVATE -O2 -Wall -Wextra)
target_link_libraries(radical_console_agent SceLibKernel_stub SceIofilemgr_stub SceAppMgr_stub)
vita_create_self(eboot.bin radical_console_agent)
vita_create_vpk(radical_console_agent.vpk RDCT00001 eboot.bin NAME "Radical console agent")
