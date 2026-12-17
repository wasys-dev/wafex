// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class FileManager;

uint64_t WafexSetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                         uint64_t GuestValue, uint64_t Size, int Flags);
uint64_t WafexLSetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                          uint64_t GuestValue, uint64_t Size, int Flags);
uint64_t WafexFSetxattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName, uint64_t GuestValue, uint64_t Size,
                          int Flags);

uint64_t WafexRemovexattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName);
uint64_t WafexLRemovexattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName);
uint64_t WafexFRemovexattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName);
} // namespace FEX::HLE
