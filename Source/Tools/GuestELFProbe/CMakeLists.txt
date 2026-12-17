# SPDX-License-Identifier: MIT
if(NOT TARGET WafexGuestIR)
  message(FATAL_ERROR "WafexGuestELFProbe requires WafexGuestIR")
endif()

add_executable(WafexGuestELFProbe main.cpp)
target_link_libraries(WafexGuestELFProbe PRIVATE WafexGuestIR)
set_target_properties(WafexGuestELFProbe PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Bin")
