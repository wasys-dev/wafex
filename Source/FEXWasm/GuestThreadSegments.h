// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
struct ThreadStateObject;
}

namespace FEX::HLE {
// Initializes the flat user GDT for a new guest thread, or binds its copied
// LDT allocation when inheriting a thread. The inherited architectural segment
// state itself is left untouched.
void FEXWasmInitializeThreadSegments(FEXCore::Core::CpuStateFrame* Frame, ThreadStateObject* Thread, bool HasInheritedThread, bool Is64BitMode);
// Selects the Linux user-mode segment selectors for execution of a signal
// handler. FS/GS and their TLS bases are preserved.
void FEXWasmSetSignalEntrySegments(FEXCore::Core::CpuStateFrame* Frame, ThreadStateObject* Thread, bool Is64BitMode);
// Returns true if CodeSelector refers to the Linux x86-64 user 32-bit
// compatibility-mode code segment (GDT index 4, selector 0x23).
inline bool FEXWasmIsCompat32CodeSelector(std::uint16_t CodeSelector) noexcept {
  constexpr std::uint16_t User32CodeSelector = 0x23;
  // Match GDT index 4 (TI=0, index=4 -> 0x20..0x23) and exclude LDT (TI=1).
  return (CodeSelector & 0xfffcU) == (User32CodeSelector & 0xfffcU);
}
// Resolves whether Frame is executing 64-bit code (true) or 32-bit WoW64
// compatibility-mode code (false, CS=0x23) given the process ELF bitness.
inline bool FEXWasmIs64BitCodeSegment(const FEXCore::Core::CpuStateFrame* Frame, bool ProcessIs64Bit) noexcept {
  if (!ProcessIs64Bit || Frame == nullptr) {
    return ProcessIs64Bit;
  }
  return !FEXWasmIsCompat32CodeSelector(Frame->State.cs_idx);
}
// Normalizes a guest RIP for the active code segment, masking to 32 bits in
// 32-bit mode or WoW64 compat32 mode (CS=0x23).
inline std::uint64_t FEXWasmNormalizeCodeSegmentRIP(const FEXCore::Core::CpuStateFrame* Frame, bool ProcessIs64Bit,
                                                   std::uint64_t RIP) noexcept {
  return FEXWasmIs64BitCodeSegment(Frame, ProcessIs64Bit) ? RIP : static_cast<std::uint32_t>(RIP);
}
inline constexpr std::uint64_t FEXWasmCompat32CacheTag = 1ULL << 63;

// Returns a mode-tagged LookupCache/TailCache key for RIP so 32-bit WoW64
// compat32 blocks (CS=0x23) can be cached without aliasing 64-bit blocks.
inline std::uint64_t FEXWasmCodeCacheKey(const FEXCore::Core::CpuStateFrame* Frame, bool ProcessIs64Bit,
                                         std::uint64_t RIP) noexcept {
  if (FEXWasmIs64BitCodeSegment(Frame, ProcessIs64Bit)) {
    return RIP;
  }
  const std::uint64_t Normalized = static_cast<std::uint32_t>(RIP);
  return ProcessIs64Bit ? (Normalized | FEXWasmCompat32CacheTag) : Normalized;
}
// Applies a far control-transfer code-segment switch (e.g. jmp far / retf /
// iret between CS=0x33 and CS=0x23), updating cs_idx, cs_cached, and rip.
inline bool FEXWasmApplyCodeSegmentTransition(FEXCore::Core::CpuStateFrame* Frame, std::uint16_t NewCS,
                                             std::uint64_t NewRIP) noexcept {
  if (Frame == nullptr || (NewCS & 0xfffcU) == 0) {
    return false;
  }
  auto& State = Frame->State;
  const std::uint32_t TableIndex = (NewCS >> 2) & 1U;
  if (State.segment_arrays[TableIndex] == nullptr) {
    return false;
  }
  const auto* Descriptor = FEXCore::Core::CPUState::GetSegmentFromIndex(State, NewCS);
  if (Descriptor == nullptr || Descriptor->P == 0 || Descriptor->S == 0 || (Descriptor->Type & 0x8) == 0) {
    return false;
  }
  State.cs_idx = NewCS;
  State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*Descriptor);
  const bool TargetIsCompat32 = Descriptor->L == 0 || FEXWasmIsCompat32CodeSelector(NewCS);
  State.rip = TargetIsCompat32 ? static_cast<std::uint32_t>(NewRIP) : NewRIP;
  return true;
}
} // namespace FEX::HLE
