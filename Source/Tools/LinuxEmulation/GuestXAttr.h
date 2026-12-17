// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class FileManager;

uint64_t WafexGetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                         uint64_t GuestValue, uint64_t Size);
uint64_t WafexLGetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                          uint64_t GuestValue, uint64_t Size);
uint64_t WafexFGetxattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName, uint64_t GuestValue, uint64_t Size);

uint64_t WafexListxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestList,
                          uint64_t Size);
uint64_t WafexLListxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestList,
                           uint64_t Size);
uint64_t WafexFListxattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestList, uint64_t Size);
} // namespace FEX::HLE
