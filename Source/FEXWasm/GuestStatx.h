// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class FileManager;

uint64_t FEXWasmStatx(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath, int Flags, uint32_t Mask,
                      uint64_t GuestOutput);
} // namespace FEX::HLE
