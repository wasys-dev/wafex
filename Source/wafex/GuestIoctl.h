// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Supports only ioctl requests with explicitly modeled guest argument shapes,
// including x86 termios/termios2 and PTY integer requests. Pointer-bearing
// requests use host-local objects and guest-memory copies.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestIoctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                  std::uint64_t GuestArgument);
