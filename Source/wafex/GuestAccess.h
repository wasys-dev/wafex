// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class FileManager;

uint64_t FEXWasmAccess(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, int Mode);
uint64_t FEXWasmFaccessat(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath, int Mode);
uint64_t FEXWasmFaccessat2(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath, int Mode,
                           int Flags);
} // namespace FEX::HLE
