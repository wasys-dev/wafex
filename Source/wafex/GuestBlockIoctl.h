// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Translates supported x86-64 block ioctl queries and mutation inputs through
// host-owned storage.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestBlockIoctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                       std::uint64_t GuestArgument);

// Translates supported fixed-width i386 block ioctl queries and mutation
// inputs through host-owned storage.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestBlockIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                         std::uint32_t GuestArgument);
