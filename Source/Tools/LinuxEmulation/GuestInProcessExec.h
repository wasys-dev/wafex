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

#ifndef WASM64_GUEST_IN_PROCESS_EXEC_STRUCT_INCLUDED
#define WASM64_GUEST_IN_PROCESS_EXEC_STRUCT_INCLUDED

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

#endif // WASM64_GUEST_IN_PROCESS_EXEC_STRUCT_INCLUDED

void SetWasmInProcessExecHandler(WasmInProcessExecHandlerFn Handler) noexcept;
[[nodiscard]] std::optional<std::uint64_t> TryWasmInProcessExec(FEXCore::Core::CpuStateFrame* Frame,
                                                                const WasmInProcessExecRequest& Request);

void CloseWasmCloexecGuestFDs(std::span<const int> ProtectedFDs) noexcept;
void ResetWasmGuestStateForExec(SyscallHandler* Handler, ThreadStateObject* ThreadObject,
                                FEXCore::Core::CpuStateFrame* Frame) noexcept;
void ResetWasmGuestStateForExecWithCacheMode(SyscallHandler* Handler, ThreadStateObject* ThreadObject,
                                             FEXCore::Core::CpuStateFrame* Frame,
                                             bool PreserveCodeCache) noexcept;

} // namespace FEX::HLE
