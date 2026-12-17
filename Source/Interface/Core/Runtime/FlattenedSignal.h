// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
using WasmFlattenedSignalReturnHandler = bool (*)(FEXCore::Core::CpuStateFrame* Frame, bool Is64BitMode,
                                                  std::uint64_t SyscallNumber);
void RegisterWasmFlattenedSignalReturnHandler(WasmFlattenedSignalReturnHandler Handler) noexcept;
bool TryHandleWasmFlattenedSignalReturn(FEXCore::Core::CpuStateFrame* Frame, bool Is64BitMode,
                                        std::uint64_t SyscallNumber);
void ClearWasmFlattenedSignals() noexcept;
} // namespace FEX::HLE
