// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86 getdents helpers. The destination is a guest virtual address and is
// translated through the active Wasm guest address space before publication.
// Results use the Linux syscall convention: byte count or negative errno.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetdents(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput,
                     std::uint32_t Count);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetdents32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput,
                       std::uint32_t Count);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetdents64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput,
                       std::uint32_t Count);
