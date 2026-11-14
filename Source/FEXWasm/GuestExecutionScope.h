// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEXCore::CPU {
class FEX_DEFAULT_VISIBILITY WasmGuestExecutionScope final {
public:
  explicit WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept;
  ~WasmGuestExecutionScope() noexcept;

  WasmGuestExecutionScope(const WasmGuestExecutionScope&) = delete;
  WasmGuestExecutionScope& operator=(const WasmGuestExecutionScope&) = delete;

private:
  FEXCore::Core::CpuStateFrame* PreviousFrame;
};

FEX_DEFAULT_VISIBILITY FEXCore::Core::CpuStateFrame* GetCurrentWasmGuestFrame() noexcept;
} // namespace FEXCore::CPU
