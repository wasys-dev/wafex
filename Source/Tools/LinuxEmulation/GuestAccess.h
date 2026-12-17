// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class FileManager;

uint64_t WafexAccess(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, int Mode);
uint64_t WafexFaccessat(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath, int Mode);
uint64_t WafexFaccessat2(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath, int Mode,
                           int Flags);
} // namespace FEX::HLE
