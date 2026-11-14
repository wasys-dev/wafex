// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86-64 vmsplice adapter. Guest iovecs are translated into host-visible
// spans and passed to the real host vmsplice syscall.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestVMSplice64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestIovec, std::uint64_t IovecCount, std::uint32_t Flags);

// i386 vmsplice adapter for the 8-byte compat iovec wire layout.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestVMSplice32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t GuestIovec, std::uint32_t IovecCount, std::uint32_t Flags);
