// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestExecutionScope.h"

namespace FEXCore::CPU {
namespace {
  constinit thread_local FEXCore::Core::CpuStateFrame* CurrentGuestFrame {};
}

WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {CurrentGuestFrame} {
  CurrentGuestFrame = Frame;
}

WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept {
  CurrentGuestFrame = PreviousFrame;
}

FEXCore::Core::CpuStateFrame* GetCurrentWasmGuestFrame() noexcept {
  return CurrentGuestFrame;
}
} // namespace FEXCore::CPU
