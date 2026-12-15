// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class SyscallHandler;
struct ThreadStateObject;

struct WasmInProcessExecRequest {
  int ExecFD {-1};
  std::string_view ProcessPath;
  std::string_view GuestName;
  char* const* Argv {nullptr};
  char* const* Envp {nullptr};
  bool TargetIs64Bit {true};
};

using WasmInProcessExecHandlerFn =
  std::optional<std::uint64_t> (*)(FEXCore::Core::CpuStateFrame* Frame, const WasmInProcessExecRequest& Request);

void SetWasmInProcessExecHandler(WasmInProcessExecHandlerFn Handler) noexcept;
[[nodiscard]] std::optional<std::uint64_t> TryWasmInProcessExec(FEXCore::Core::CpuStateFrame* Frame,
                                                                const WasmInProcessExecRequest& Request);

void CloseWasmCloexecGuestFDs(std::span<const int> ProtectedFDs) noexcept;
void ResetWasmGuestStateForExec(SyscallHandler* Handler, ThreadStateObject* ThreadObject,
                                FEXCore::Core::CpuStateFrame* Frame) noexcept;

} // namespace FEX::HLE
