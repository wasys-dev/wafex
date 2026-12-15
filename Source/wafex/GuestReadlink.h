// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class FileManager;

uint64_t FEXWasmReadlink(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath,
                         uint64_t GuestBuffer, uint32_t BufferSizeBits, bool IsAt);
} // namespace FEX::HLE
