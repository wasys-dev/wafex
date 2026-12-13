// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <atomic>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmSetSyscallUserDispatch64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Mode, std::uint64_t Offset,
  std::uint64_t Length, std::uint64_t SelectorGuestAddr);

// Returns 1 if the syscall must be trapped with SIGSYS (SYS_USER_DISPATCH),
// 0 if the syscall is allowed.
extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmTrySyscallUserDispatch(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t JITPC);

extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmClearSyscallUserDispatchForThread(
  FEXCore::Core::CpuStateFrame* Frame);

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmHasSyscallUserDispatchEnabled() noexcept;
FEX_DEFAULT_VISIBILITY const std::atomic<std::uint32_t>* FEXWasmGetSyscallUserDispatchFlagPtr() noexcept;
