// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class FileManager;

std::uint64_t FEXWasmGuestOpenAt2(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, std::int32_t DirFD,
                                 std::uint64_t GuestPath, std::uint64_t GuestHow, std::uint64_t Size);
} // namespace FEX::HLE
