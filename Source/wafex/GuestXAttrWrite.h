// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class FileManager;

uint64_t FEXWasmSetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                         uint64_t GuestValue, uint64_t Size, int Flags);
uint64_t FEXWasmLSetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                          uint64_t GuestValue, uint64_t Size, int Flags);
uint64_t FEXWasmFSetxattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName, uint64_t GuestValue, uint64_t Size,
                          int Flags);

uint64_t FEXWasmRemovexattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName);
uint64_t FEXWasmLRemovexattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName);
uint64_t FEXWasmFRemovexattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName);
} // namespace FEX::HLE
