# SPDX-License-Identifier: MIT
# Disable ThinLTO on SJLJ setjmp/longjmp translation units so wasm-ld sees
# matching try/catch EH frames and __wasm_longjmp calls on worker thread exit.
# Deferred until the end of top-level configure so subdirectory scopes exist.
function(_fex_apply_sjlj_nolto)
  set(_fex_root "${CMAKE_SOURCE_DIR}")
  if(EXISTS "${CMAKE_SOURCE_DIR}/External/FEX/FEXCore/CMakeLists.txt")
    set(_fex_root "${CMAKE_SOURCE_DIR}/External/FEX")
  endif()
  set(_pairs
    "${_fex_root}/FEXCore/Source/Utils/LongJump.cpp|${_fex_root}/FEXCore/Source"
    "${_fex_root}/Source/Tools/LinuxEmulation/LinuxSyscalls/Utils/Threads.cpp|${_fex_root}/Source/Tools/LinuxEmulation"
  )
  foreach(_pair IN LISTS _pairs)
    string(REPLACE "|" ";" _parts "${_pair}")
    list(GET _parts 0 _src)
    list(GET _parts 1 _dir)
    if(EXISTS "${_src}" AND EXISTS "${_dir}/CMakeLists.txt")
      set_source_files_properties("${_src}" DIRECTORY "${_dir}" PROPERTIES COMPILE_OPTIONS "-fno-lto")
    endif()
  endforeach()
endfunction()

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _fex_apply_sjlj_nolto)
