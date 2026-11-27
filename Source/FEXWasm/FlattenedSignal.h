// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
bool TryHandleWasmFlattenedSignalReturn(FEXCore::Core::CpuStateFrame* Frame, bool Is64BitMode,
                                        std::uint64_t SyscallNumber);
void ClearWasmFlattenedSignals() noexcept;
} // namespace FEX::HLE
