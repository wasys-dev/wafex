// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEXCore::CPU {
#ifndef WAFEX_GUEST_EXECUTION_SCOPE_CLASS_INCLUDED
#define WAFEX_GUEST_EXECUTION_SCOPE_CLASS_INCLUDED

class FEX_DEFAULT_VISIBILITY WasmGuestExecutionScope final {
public:
  explicit WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept;
  ~WasmGuestExecutionScope() noexcept;

  WasmGuestExecutionScope(const WasmGuestExecutionScope&) = delete;
  WasmGuestExecutionScope& operator=(const WasmGuestExecutionScope&) = delete;

private:
  FEXCore::Core::CpuStateFrame* PreviousFrame;
};

#endif // WAFEX_GUEST_EXECUTION_SCOPE_CLASS_INCLUDED

FEX_DEFAULT_VISIBILITY FEXCore::Core::CpuStateFrame* GetCurrentWasmGuestFrame() noexcept;
} // namespace FEXCore::CPU
