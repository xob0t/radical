# Appends a line to the build-time log (docs/build.md): when, which checkout and build folder, the target, how long
# the build has run, and the compiler cache's hits. CMakeLists.txt runs it after radical links (TARGET=radical) and
# after every default target is built (TARGET=all):
#
#   cmake -DTIMES=<tsv> -DCHECKOUT=<dir> -DBUILD_DIR=<dir> -DCCACHE=ON|OFF -DTARGET=<name> -P tools/build_times.cmake
#
# The build's start comes from .ninja_log: an entry's end (ms since the build started) and its output's time give the
# start, and the entries at the end of the log that agree on it are this build's. The cache's hits are the lines
# ccache appended to <build>/ccache-stats.log (its stats_log) since the build started; <build>/build-times.state
# remembers where that was. The work runs in a child process whose result is ignored, so the log can never fail a
# build.

if(NOT DEFINED RADICAL_BUILD_TIMES_CHILD)
  execute_process(COMMAND "${CMAKE_COMMAND}" -DRADICAL_BUILD_TIMES_CHILD=1 "-DTIMES=${TIMES}" "-DCHECKOUT=${CHECKOUT}"
                          "-DBUILD_DIR=${BUILD_DIR}" "-DCCACHE=${CCACHE}" "-DTARGET=${TARGET}" -P "${CMAKE_CURRENT_LIST_FILE}"
                  RESULT_VARIABLE ignored OUTPUT_QUIET ERROR_QUIET TIMEOUT 30)
  return()
endif()

string(TIMESTAMP now_s "%s" UTC)
math(EXPR now_ms "${now_s} * 1000")

# This build's entries in .ninja_log (v5 and later: start ms, end ms, output time, output, hash).
set(seconds "")
set(compiles 0)
set(t0_ms "")
set(anchor "")
set(regen "")
set(starts "")
set(log "${BUILD_DIR}/.ninja_log")
if(EXISTS "${log}")
  file(SIZE "${log}" size)
  set(offset 0)
  if(size GREATER 1048576)
    math(EXPR offset "${size} - 1048576")
  endif()
  file(READ "${log}" text OFFSET ${offset})
  string(REPLACE ";" "," text "${text}")
  string(REPLACE "\n" ";" lines "${text}")
  list(REVERSE lines)
  foreach(line IN LISTS lines)
    if(NOT line MATCHES "^([0-9]+)\t([0-9]+)\t([0-9]+)\t([^\t]+)\t")
      continue()
    endif()
    set(end_ms "${CMAKE_MATCH_2}")
    set(mtime "${CMAKE_MATCH_3}")
    set(out "${CMAKE_MATCH_4}")
    if(mtime STREQUAL "0")
      continue()
    endif()
    # Ninja's output time: on Windows 100 ns units since 2001-01-01 less 10400 s (its own constant), elsewhere ns
    # since 1970. Converted to ms since 1970, less the entry's end, it is when the build started.
    if(CMAKE_HOST_WIN32)
      math(EXPR start "${mtime} / 10000 + 978296800000 - ${end_ms}")
    else()
      math(EXPR start "${mtime} / 1000000 - ${end_ms}")
    endif()
    # The entry's output time less its end is when the build started, give or take: an output can be written well
    # before its step ends, and a step that didn't rewrite its output (restat) keeps an older time. The build's start
    # is the median of the starts within a minute of the newest entry's, or, when the build re-ran CMake first (its
    # build.ninja entry), that step's start: Ninja then restarts, and the later steps count from the restart.
    if(anchor STREQUAL "")
      math(EXPR idle "${now_ms} - ${start} - ${end_ms}")
      if(idle GREATER 600000)
        continue()  # an earlier build's, or an output that wasn't rewritten
      endif()
      set(anchor ${start})
    endif()
    if(out MATCHES "(^|[/\\])build\\.ninja$")
      # CMake re-ran: Ninja restarted when it ended, so its end is the anchor's start.
      math(EXPR d "${start} + ${end_ms} - ${anchor}")
      if(d LESS 60000 AND d GREATER -60000 AND (regen STREQUAL "" OR start LESS regen))
        set(regen ${start})
      endif()
    endif()
    math(EXPR d "${start} - ${anchor}")
    if(d GREATER 60000 OR d LESS -60000)
      continue()
    endif()
    list(APPEND starts ${start})
    if(out MATCHES "\\.(obj|o)$")
      math(EXPR compiles "${compiles} + 1")
    endif()
  endforeach()
  if(starts)
    list(SORT starts COMPARE NATURAL)
    list(LENGTH starts n)
    math(EXPR mid "${n} / 2")
    list(GET starts ${mid} t0_ms)
    if(NOT regen STREQUAL "" AND regen LESS t0_ms)
      set(t0_ms ${regen})
    endif()
  endif()
  if(NOT t0_ms STREQUAL "")
    math(EXPR tenths "(${now_ms} - ${t0_ms}) / 100")
    math(EXPR whole "${tenths} / 10")
    math(EXPR frac "${tenths} % 10")
    set(seconds "${whole}.${frac}")
  endif()
endif()

# The compiler cache's results since the build started.
set(hits "")
set(misses "")
set(rate "")
set(stats "${BUILD_DIR}/ccache-stats.log")
set(state "${BUILD_DIR}/build-times.state")
if(CCACHE AND EXISTS "${stats}" AND NOT t0_ms STREQUAL "")
  file(SIZE "${stats}" size)
  set(from 0)
  if(EXISTS "${state}")
    file(READ "${state}" st)
    if(st MATCHES "^(-?[0-9]+) ([0-9]+) ([0-9]+)")
      math(EXPR d "${CMAKE_MATCH_1} - ${t0_ms}")
      if(d LESS_EQUAL 60000 AND d GREATER_EQUAL -60000)
        set(from ${CMAKE_MATCH_2})  # an earlier line of this build: the same start
        set(t0_ms ${CMAKE_MATCH_1})
      else()
        set(from ${CMAKE_MATCH_3})
      endif()
    endif()
  endif()
  if(from GREATER size)
    set(from 0)  # the stats log was deleted since
  endif()
  set(text "")
  if(size GREATER from)
    file(READ "${stats}" text OFFSET ${from})
  endif()
  string(REGEX MATCHALL "(^|\n)(direct|preprocessed)_cache_hit\r?\n" h "${text}")
  string(REGEX MATCHALL "(^|\n)cache_miss\r?\n" m "${text}")
  list(LENGTH h hits)
  list(LENGTH m misses)
  math(EXPR calls "${hits} + ${misses}")
  if(calls GREATER 0)
    math(EXPR pct "${hits} * 1000 / ${calls}")
    math(EXPR whole "${pct} / 10")
    math(EXPR frac "${pct} % 10")
    set(rate "${whole}.${frac}%")
  endif()
  file(WRITE "${state}" "${t0_ms} ${from} ${size}\n")
endif()

string(TIMESTAMP when "%Y-%m-%d %H:%M:%S")
get_filename_component(dir "${TIMES}" DIRECTORY)
file(MAKE_DIRECTORY "${dir}")
file(LOCK "${TIMES}.lock" GUARD PROCESS TIMEOUT 10 RESULT_VARIABLE locked)
if(NOT locked STREQUAL "0")
  return()
endif()
if(NOT EXISTS "${TIMES}")
  file(WRITE "${TIMES}" "time\tcheckout\tbuild_dir\ttarget\tseconds\tcompiles\tccache_hits\tccache_misses\thit_rate\n")
endif()
file(APPEND "${TIMES}"
     "${when}\t${CHECKOUT}\t${BUILD_DIR}\t${TARGET}\t${seconds}\t${compiles}\t${hits}\t${misses}\t${rate}\n")
