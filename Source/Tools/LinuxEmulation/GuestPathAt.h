// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <sys/types.h>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
uint64_t WafexMkdirat(FEXCore::Core::CpuStateFrame* Frame, int DirFD, uint64_t GuestPath, mode_t Mode);
uint64_t WafexUnlinkat(FEXCore::Core::CpuStateFrame* Frame, int DirFD, uint64_t GuestPath, int Flags);
uint64_t WafexRenameat(FEXCore::Core::CpuStateFrame* Frame, int OldDirFD, uint64_t GuestOldPath, int NewDirFD,
                         uint64_t GuestNewPath);
uint64_t WafexRenameat2(FEXCore::Core::CpuStateFrame* Frame, int OldDirFD, uint64_t GuestOldPath, int NewDirFD,
                          uint64_t GuestNewPath, unsigned int Flags);
uint64_t WafexLinkat(FEXCore::Core::CpuStateFrame* Frame, int OldDirFD, uint64_t GuestOldPath, int NewDirFD,
                       uint64_t GuestNewPath, int Flags);
uint64_t WafexSymlinkat(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestTarget, int NewDirFD, uint64_t GuestLinkPath);
} // namespace FEX::HLE
