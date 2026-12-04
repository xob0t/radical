# radical_vita_packed_self(<eboot> <elf target> [UNSAFE]): vitasdk's vita_create_self, with the relocation table
# packed between vita-elf-create and vita-make-fself (tools/vita/relpack, docs/vita-game.md "Packed relocations").
#
#   vita-elf-create <elf> <elf>.velf
#   python3 -I tools/vita/relpack/relpack.py <elf>.velf <elf>.packed.velf --stats <elf>.relpack.json
#   vita-make-fself -c [-s] <elf>.packed.velf <eboot>.out   (copied to <eboot>, target <eboot>-self)
#
# The same outputs and target names as vita_create_self (compressed; safe unless UNSAFE), and the same
# VITA_ELF_CREATE_FLAGS / VITA_MAKE_FSELF_FLAGS.

set(RADICAL_RELPACK_PY "${CMAKE_CURRENT_LIST_DIR}/../../tools/vita/relpack/relpack.py")
get_filename_component(RADICAL_RELPACK_PY "${RADICAL_RELPACK_PY}" ABSOLUTE)

function(radical_vita_packed_self target source)
  cmake_parse_arguments(_rp "UNSAFE" "" "" ${ARGN})
  find_package(Python3 3.8 COMPONENTS Interpreter REQUIRED)
  if(NOT EXISTS "${RADICAL_RELPACK_PY}")
    message(FATAL_ERROR "radical_vita_packed_self: no ${RADICAL_RELPACK_PY}")
  endif()
  set(_elf "$<TARGET_FILE:${source}>")
  set(_base "${CMAKE_CURRENT_BINARY_DIR}/${source}")
  set(_velf "${_base}.velf")
  set(_packed "${_base}.packed.velf")
  set(_stats "${_base}.relpack.json")
  set(_out "${CMAKE_CURRENT_BINARY_DIR}/${target}.out")

  set(_elf_flags "${VITA_ELF_CREATE_FLAGS}")
  separate_arguments(_elf_flags)
  set(_fself_flags "${VITA_MAKE_FSELF_FLAGS}")
  separate_arguments(_fself_flags)
  list(APPEND _fself_flags -c)
  if(NOT _rp_UNSAFE)
    list(APPEND _fself_flags -s)
  endif()

  add_custom_command(OUTPUT "${_velf}"
    COMMAND "${VITA_ELF_CREATE}" ${_elf_flags} "${_elf}" "${_velf}"
    DEPENDS ${source}
    COMMENT "Converting to Sony ELF ${source}.velf"
    VERBATIM)
  add_custom_command(OUTPUT "${_packed}" "${_stats}"
    COMMAND "${Python3_EXECUTABLE}" -I "${RADICAL_RELPACK_PY}" "${_velf}" "${_packed}" --stats "${_stats}"
    DEPENDS "${_velf}" "${RADICAL_RELPACK_PY}"
    COMMENT "Packing the relocations of ${source}.velf"
    VERBATIM)
  add_custom_command(OUTPUT "${_out}"
    COMMAND "${VITA_MAKE_FSELF}" ${_fself_flags} "${_packed}" "${_out}"
    DEPENDS "${_packed}"
    COMMENT "Creating SELF ${target}"
    VERBATIM)
  add_custom_target(${target}-self ALL
    DEPENDS "${_out}"
    COMMAND "${CMAKE_COMMAND}" -E copy "${_out}" "${target}"
    BYPRODUCTS "${target}"
    VERBATIM)
  add_dependencies(${target}-self ${source})
endfunction()
