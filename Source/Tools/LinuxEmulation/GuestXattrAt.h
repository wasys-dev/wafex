// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class FileManager;

uint64_t WafexSetxattrAt(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int32_t DFD, uint64_t GuestPath, uint32_t AtFlags,
                           uint64_t GuestName, uint64_t GuestArgs, uint64_t UserSize);
uint64_t WafexGetxattrAt(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int32_t DFD, uint64_t GuestPath, uint32_t AtFlags,
                           uint64_t GuestName, uint64_t GuestArgs, uint64_t UserSize);
uint64_t WafexListxattrAt(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int32_t DFD, uint64_t GuestPath, uint32_t AtFlags,
                            uint64_t GuestList, uint64_t Size);
uint64_t WafexRemovexattrAt(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int32_t DFD, uint64_t GuestPath, uint32_t AtFlags,
                              uint64_t GuestName);
} // namespace FEX::HLE
