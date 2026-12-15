// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

enum class FEXWasmGuestFcntlABI : std::uint32_t {
  X86_64,
  X86_32,
  X86_32_Fcntl64,
};

// x64 fcntl adapter. Pointer arguments are decoded into host-owned objects;
// the argument is never forwarded as a guest address to host fcntl.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFcntl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Command, std::uint64_t Argument);

// ABI-aware pointer command adapter used by the i386 syscall entrypoints.
// Scalar commands remain in their existing frontend handlers.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestFcntlPointer(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Command, std::uint64_t Argument, FEXWasmGuestFcntlABI ABI);
