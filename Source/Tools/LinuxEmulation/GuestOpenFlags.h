// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>

namespace FEX::HLE {
// Linux ARM swaps two pairs of open flags relative to the asm-generic
// layout used by Wasm and x86. The permutation is its own inverse, so it
// applies both to syscall inputs and to the result of F_GETFL.
constexpr int RemapArmOpenFlags(int Flags) {
  constexpr int DirectoryAndNoFollow = 0040000 | 0100000;
  constexpr int DirectAndLargeFile = 0200000 | 0400000;
  return (Flags & ~(DirectoryAndNoFollow | DirectAndLargeFile)) |
         ((Flags & DirectoryAndNoFollow) << 2) | ((Flags & DirectAndLargeFile) >> 2);
}

static_assert(RemapArmOpenFlags(0040000) == 0200000);
static_assert(RemapArmOpenFlags(0100000) == 0400000);
static_assert(RemapArmOpenFlags(0200000 | 0400000 | 02000000) == (0040000 | 0100000 | 02000000));

inline int GuestOpenFlagsAsX86(const FEXCore::Core::CpuStateFrame* Frame, int Flags) {
#if defined(ARCHITECTURE_wasm64)
  const auto Arch = static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag);
  if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::Arm32) {
    return RemapArmOpenFlags(Flags);
  }
#else
  (void)Frame;
#endif
  return Flags;
}
} // namespace FEX::HLE
