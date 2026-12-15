// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86-64/i386 socket queue/urgent-mark/pgrp requests with an int argument.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSocketIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                          std::uint64_t GuestArgument);

// Reject pointer-bearing unhandled ioctls rather than forwarding raw guest
// addresses to the host kernel.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestUnhandledIoctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                            std::uint64_t GuestArgument);
