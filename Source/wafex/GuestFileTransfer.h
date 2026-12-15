// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSendfile64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t OutFD,
                                                                       std::int32_t InFD, std::uint64_t GuestOffset, std::uint64_t Count);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestCopyFileRange64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t InFD, std::uint64_t GuestInOffset, std::int32_t OutFD,
                            std::uint64_t GuestOutOffset, std::uint64_t Length, std::uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSplice64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t InFD,
                                                                     std::uint64_t GuestInOffset, std::int32_t OutFD,
                                                                     std::uint64_t GuestOutOffset, std::uint64_t Length, std::uint32_t Flags);

// x86 syscall ABI adapters. Guest pointer arguments are 32-bit addresses even
// though the Wasm host process uses 64-bit pointers.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSendfile32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t OutFD,
                                                                       std::int32_t InFD, std::uint32_t GuestOffset, std::uint32_t Count);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSendfile64X32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t OutFD, std::int32_t InFD, std::uint32_t GuestOffset, std::uint32_t Count);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestCopyFileRange32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t InFD, std::uint32_t GuestInOffset, std::int32_t OutFD,
                            std::uint32_t GuestOutOffset, std::uint32_t Length, std::uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSplice32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t InFD,
                                                                     std::uint32_t GuestInOffset, std::int32_t OutFD,
                                                                     std::uint32_t GuestOutOffset, std::uint32_t Length, std::uint32_t Flags);
