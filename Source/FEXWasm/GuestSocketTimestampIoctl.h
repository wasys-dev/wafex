// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86-64 socket receive timestamp ioctl requests with a 16-byte output ABI.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSocketTimestampIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint64_t GuestArgument);

// i386 socket timestamp requests use an 8-byte legacy timeval/timespec or a
// 16-byte time64 timeval/timespec. GuestArgument is a 32-bit guest address.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSocketTimestampIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint32_t GuestArgument);
