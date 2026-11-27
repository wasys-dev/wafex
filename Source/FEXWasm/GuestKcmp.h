// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86 Linux kcmp(2) syscall adapter. Translates the KCMP_EPOLL_TFD slot
// descriptor from guest memory; X32 callers pass zero-extended idx1/idx2.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestKcmp64(
  FEXCore::Core::CpuStateFrame* Frame,
  std::int32_t Pid1,
  std::int32_t Pid2,
  std::int32_t Type,
  std::uint64_t Idx1,
  std::uint64_t Idx2);
