// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestAddKey64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Type,
                                                                     std::uint64_t Description, std::uint64_t Payload,
                                                                     std::uint64_t PayloadLength, std::int32_t KeyringID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestRequestKey64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Type,
                                                                         std::uint64_t Description, std::uint64_t CalloutInfo,
                                                                         std::int32_t DestinationKeyringID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestKeyctl64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint64_t Arg2, std::uint64_t Arg3, std::uint64_t Arg4, std::uint64_t Arg5);

// The compat entry points take the x86-32 syscall wire words. Guest pointers
// and sizes are zero-extended; key serial arguments retain their signed 32-bit
// interpretation before the helpers call the host's native key syscalls.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestAddKey32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Type,
                                                                     std::uint32_t Description, std::uint32_t Payload,
                                                                     std::uint32_t PayloadLength, std::int32_t KeyringID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestRequestKey32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Type,
                                                                         std::uint32_t Description, std::uint32_t CalloutInfo,
                                                                         std::int32_t DestinationKeyringID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestKeyctl32(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Command, std::uint32_t Arg2, std::uint32_t Arg3, std::uint32_t Arg4, std::uint32_t Arg5);
