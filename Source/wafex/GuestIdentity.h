// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEX::HLE {
// Reads one of the kernel's 16-bit identity overflow settings. This is an
// internal compatibility helper shared by legacy identity and stat paths.
int ReadOverflowID(const char* ProcPath, std::uint16_t* OverflowID) noexcept;
} // namespace FEX::HLE

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetresuid64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t RealUID, std::uint64_t EffectiveUID, std::uint64_t SavedUID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetresgid64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t RealGID, std::uint64_t EffectiveGID, std::uint64_t SavedGID);

// i386 legacy getres* syscalls write 16-bit ids through 32-bit guest pointers.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetresuid16(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t RealUID, std::uint32_t EffectiveUID, std::uint32_t SavedUID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetresgid16(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t RealGID, std::uint32_t EffectiveGID, std::uint32_t SavedGID);
